/*
 * Radikal Bikers universal aspect-ratio fix (DSOUND.dll proxy).
 *
 * The game projects its 3D plane coordinates to the screen as
 *   sx = (x + XMAX) * scaleX - 0.5      sy = (YMAX - y) * scaleY - 0.5
 * and clamps vertices to x in [XMIN, XMAX], y in [YMIN, YMAX].
 * Stock values are for 4:3 only: XMAX=288, XMIN=-288, YMAX=216, YMIN=-216,
 * scaleX = W/576, scaleY = H/432. On any other aspect that stretches the
 * picture and pushes it off the right edge.
 *
 * For any W x H we use one uniform scale s = min(W/576, H/432) (no
 * stretching), and widen the plane to exactly cover the screen, centered:
 *   XMAX = -XMIN = W/(2s),  YMAX = -YMIN = H/(2s),  scaleX = scaleY = s.
 * Wider than 4:3 -> more view at the sides; narrower -> more view top/bottom.
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mmsystem.h>
#include <string.h>
#include <math.h>

/* launcher / message language: 0 Italian, 1 English ([Launcher] Language=auto|it|en) */
static int g_lang;
#define TR(it, en) (g_lang ? (en) : (it))
static HWND g_gameWnd;                    /* the game's main window */

#include "music.c"
#include "textures.c"

typedef HRESULT (WINAPI *DirectSoundCreate_t)(const GUID*, LPVOID*, LPUNKNOWN);
static DirectSoundCreate_t g_real_DirectSoundCreate = NULL;

static void LoadRealDSound(void) {
    char sysdir[MAX_PATH], path[MAX_PATH];
    GetSystemDirectoryA(sysdir, MAX_PATH);
    wsprintfA(path, "%s\\dsound.dll", sysdir);
    HMODULE real = LoadLibraryA(path);
    if (real)
        g_real_DirectSoundCreate = (DirectSoundCreate_t)GetProcAddress(real, "DirectSoundCreate");
}

/* radikalb.exe imports this by ordinal 1 only. */
__declspec(dllexport) HRESULT WINAPI DirectSoundCreate(const GUID* lpGuid, LPVOID* ppDS, LPUNKNOWN pUnkOuter) {
    if (!g_real_DirectSoundCreate) LoadRealDSound();
    if (!g_real_DirectSoundCreate) return E_FAIL;
    HRESULT hr = g_real_DirectSoundCreate(lpGuid, ppDS, pUnkOuter);
    if (hr == 0 && ppDS) g_musDS = *ppDS;          /* the external music player uses the same device */
    return hr;
}

#define GAME_WIDTH   ((volatile int*)0x00483040)
#define GAME_HEIGHT  ((volatile int*)0x00483044)
#define SCALE_X      ((volatile float*)0x0B5CA7C0)
#define SCALE_Y      ((volatile float*)0x0B5CA56C)
#define PLANE_YMAX   ((volatile float*)0x0047CA28)
#define PLANE_YMIN   ((volatile float*)0x0047CA2C)
#define PLANE_XMAX   ((volatile float*)0x0047CA30)
#define PLANE_XMIN   ((volatile float*)0x0047CA34)

static int IsCommitted(void* addr) {
    MEMORY_BASIC_INFORMATION mbi;
    return VirtualQuery(addr, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT;
}

/*
 * Near-clip distance. The (statically recompiled) DSP drops vertices whose depth
 * index (z / 0.0025, i.e. the slot in its reciprocal table) is below a threshold,
 * set per object as 40 (or 5 for objects flagged as very near). In 4:3 the
 * resulting clip line on walls beside the camera falls off-screen; on wider
 * screens it shows up at the sides as missing wall. Scale the threshold by
 * 288 / half-width so the clip line moves out by the same factor the view
 * widened: 40 at 4:3, 30 at 16:9, 22 at 21:9. Never below the game's own 5.
 */
static const DWORD kNearImm[2] = { 0x00410D5E, 0x00410E94 };   /* imm32 of "mov ecx, 0x28" */

static void SetNearThreshold(int t) {
    for (int i = 0; i < 2; i++) {
        unsigned char* p = (unsigned char*)kNearImm[i];
        if (p[-1] != 0xB9) continue;                  /* not "mov ecx, imm32": different exe */
        int cur = *(int*)p;
        if (cur == t || cur < 5 || cur > 40) continue;
        DWORD old;
        VirtualProtect(p, 4, PAGE_EXECUTE_READWRITE, &old);
        *(int*)p = t;
        VirtualProtect(p, 4, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, 4);
    }
}

float g_cullScale = 1.0f;   /* object view-cone widening, see CullStub */
float g_cullB = 1.0f;       /* the same for objects whose centre is behind the camera: |x| <= z + B r */
float g_cullK = 1.0f, g_cullC = 1.0f;   /* cone used by CullStub: |x| <= K z + C r */
static int g_cullTest;      /* test: RB_CULLTEST=<file> */
static void CullSetCone(void);
float g_aspect = 0.0f;      /* picture aspect chosen in the launcher, 0 = same as the screen */
float g_offX, g_offY;       /* picture offset inside the screen (centred) */
typedef struct { LONG x1, y1, x2, y2; } BandRect;
static BandRect g_bands[2];   /* black bands cleared after each frame */
static volatile int g_bandN;

/*
 * Always full detail (no LOD). The 68020 game code (ROM 0x261B2) sends NPCs,
 * cars and other moving objects to the DSP. For objects with a LOD entry
 * (table at ROM 0x12F66: squared switch distance 1000^2..1500^2 and a "far"
 * model) it swaps in a flat, non-animated sprite once the object is farther
 * than the threshold:
 *     cmp.l d6,d1 ; blt.b near ; move.w $12(a3,d0.w),d2 ; moveq #0,d3
 * Turning that blt into bra keeps the animated 3D model at any distance.
 * The 68020 address space is a big-endian 16 MB array at 0x06578200; the ROM is
 * copied there after startup, so this is applied (and re-checked) from FixThread.
 */
#define M68K_MEM   0x06578200u
#define LOD_PATCH  (M68K_MEM + 0x26246u)

static void ForceFullDetail(void) {
    static const unsigned char orig[20] = {
        0x30,0x29,0x00,0x52, 0x67,0x14, 0xeb,0x48, 0x2c,0x33,0x00,0x0e, 0x67,0x0c,
        0xb2,0x86, 0x6d,0x08, 0x34,0x33 };
    unsigned char* p = (unsigned char*)LOD_PATCH;
    if (!IsCommitted(p) || memcmp(p, orig, sizeof(orig)) != 0) return;   /* not loaded yet, done, or other ROM */
    p[16] = 0x60;                                   /* blt.b -> bra.b, same target */
}


static DWORD WINAPI FixThread(LPVOID unused) {
    (void)unused;
    DWORD old;
    /* the plane bounds live in .rdata */
    VirtualProtect((void*)PLANE_YMAX, 16, PAGE_READWRITE, &old);

    for (;;) {
        if (IsCommitted((void*)GAME_WIDTH) && IsCommitted((void*)SCALE_X)) {
            int w = *GAME_WIDTH, h = *GAME_HEIGHT;
            if (w >= 160 && w <= 16384 && h >= 120 && h <= 16384) {
                /* picture area: the whole screen, or the chosen aspect centred
                   in it (black bands above/below or at the sides: the game
                   clips everything to the plane bounds below) */
                float aw = (float)w, ah = (float)h;
                if (g_aspect > 0.0f) {
                    if ((float)w / h > g_aspect) aw = h * g_aspect; else ah = w / g_aspect;
                }
                float sx = aw / 576.0f, sy = ah / 432.0f;
                float s = sx < sy ? sx : sy;
                float hw = aw / (2.0f * s), hh = ah / (2.0f * s);
                /* the emulator maps to pixels from the top-left corner:
                   centre the picture and keep the bands black */
                int ox = (int)((w - aw) / 2.0f + 0.5f), oy = (int)((h - ah) / 2.0f + 0.5f);
                g_offX = (float)ox; g_offY = (float)oy;
                BandRect b0 = { 0, 0, w, h }, b1 = b0;
                int n = 0;
                if (oy > 0)      { b0.y2 = oy; b1.y1 = h - oy; n = 2; }
                else if (ox > 0) { b0.x2 = ox; b1.x1 = w - ox; n = 2; }
                g_bands[0] = b0; g_bands[1] = b1; g_bandN = n;
                *PLANE_XMAX = hw;
                *PLANE_XMIN = -hw;
                *PLANE_YMAX = hh;
                *PLANE_YMIN = -hh;
                *SCALE_X = s;
                *SCALE_Y = s;
                /* 22 at 4:3, 12 at 21:9: closer clip = no seeing through
                 * walls when brushing past them in narrow streets */
                int t = (int)(22.0f * 288.0f / hw + 0.5f);
                if (t > 40) t = 40;
                if (t < 8) t = 8;
                SetNearThreshold(t);
                g_cullScale = hw > 288.0f ? hw / 288.0f : 1.0f;
                CullSetCone();
            }
        }
        ForceFullDetail();
        Sleep(250);
    }
    return 0;
}

/* Race clock: elapsed milliseconds, big-endian u32 in emulated 68k RAM.
 * The "X-LEFT" countdown and the lap time are both derived from it. */
#define RACE_CLOCK   ((volatile unsigned char*)0x0755C550)
#define FREEZE_KEY   VK_F11

static unsigned ReadTimer(void) {
    volatile unsigned char* p = RACE_CLOCK;
    return ((unsigned)p[0] << 24) | ((unsigned)p[1] << 16) | ((unsigned)p[2] << 8) | p[3];
}

static void WriteTimer(unsigned v) {
    volatile unsigned char* p = RACE_CLOCK;
    p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);  p[3] = (unsigned char)v;
}

static int GameHasFocus(void) {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

static DWORD WINAPI TimerFreezeThread(LPVOID unused) {
    (void)unused;
    timeBeginPeriod(1);
    int frozen = 0, keyWasDown = 0;
    unsigned hold = 0;
    for (;;) {
        int keyDown = (GetAsyncKeyState(FREEZE_KEY) & 0x8000) != 0;
        if (keyDown && !keyWasDown && GameHasFocus() && IsCommitted((void*)RACE_CLOCK)) {
            frozen = !frozen;
            hold = ReadTimer();
            Beep(frozen ? 1200 : 500, 120);
        }
        keyWasDown = keyDown;

        if (frozen) {
            unsigned cur = ReadTimer();
            /* undo only normal clock advance; accept resets (new lap, new
             * race) so the rest of the game keeps working */
            if (cur > hold && cur - hold < 2000)
                WriteTimer(hold);
            else
                hold = cur;
        }
        Sleep(1);
    }
    return 0;
}

/*
 * Depth fix (bridge deck vanishing under the river, and similar).
 * The Gaelco hardware compares depth per pixel as z0 * z (smaller = nearer).
 * The emulator sends that same value per VERTEX and lets the GPU interpolate it
 * linearly across the triangle, but z0 * z = z0 / (1/z) is not linear in screen
 * space. On huge polygons near the camera the interpolated depth is far off,
 * by a different amount for each polygon, so the river beats the bridge deck
 * that is actually in front of it. MAME computes it per pixel and is right.
 * Its reciprocal (1/z) / z0 IS linear in screen space and gives the same order
 * (reversed), so we send A - B / (z0 * z): exact per pixel, same order as the
 * hardware. Negative-z0 polygons (sky backdrop drawn first at ~0.976, HUD drawn
 * last at ~0.006) keep their constant depth; the scene is mapped between them.
 */
#define DEPTH_HOOK_ADDR  0x00403987
#define DEPTH_HOOK_RET   0x00403990
#define DEPTH_WMAX       16384.0f

volatile int   g_depthFix = 1;
float          g_depthA   = 0.975f;
float          g_depthLo  = 0.0065f;
float          g_depthB   = (0.975f - 0.0065f) / DEPTH_WMAX;
unsigned       g_depthRet = DEPTH_HOOK_RET;
float          g_depthBg  = 0.999f;

void DepthStub(void);
__asm__(
    ".globl _DepthStub\n"
    "_DepthStub:\n"
    "    movl 0x24(%esp), %ebp\n"
    "    flds (%ebp)\n"
    "    fadds _g_offX\n"
    "    fstps (%ebp)\n"
    "    flds 4(%ebp)\n"
    "    fadds _g_offY\n"
    "    fstps 4(%ebp)\n"
    "    cmpl $0, _g_depthFix\n"
    "    je   1f\n"
    "    cmpb $0, -4(%edi)\n"          /* negative z0: sky backdrop / HUD */
    "    jne  2f\n"
    "    flds _g_depthB\n"
    "    fdivs (%eax)\n"               /* B / (z0*z) */
    "    fsubrs _g_depthA\n"           /* A - B / (z0*z) */
    "    flds _g_depthLo\n"
    "    fcomi %st(1), %st\n"
    "    fcmovbe %st(1), %st\n"        /* max(Lo, ...) */
    "    fstps 8(%ebp)\n"
    "    fstp %st(0)\n"
    "    jmp *_g_depthRet\n"
    /* Constant-depth polygons (sky backdrop drawn first, HUD drawn last) keep
     * their depth, but the backdrop can land just past 1.0 (e.g. 1.012) and
     * would be dropped by the far plane, leaving black holes that only show on
     * wide screens. Clamp to just under 1.0: still behind the whole scene. */
    "2:  flds (%eax)\n"
    "    flds _g_depthBg\n"
    "    fcomi %st(1), %st\n"
    "    fcmovnbe %st(1), %st\n"       /* min(sz, BgMax) */
    "    fstps 8(%ebp)\n"
    "    fstp %st(0)\n"
    "    jmp *_g_depthRet\n"
    "1:  movl (%eax), %ecx\n"          /* original behaviour */
    "    movl %ecx, 8(%ebp)\n"
    "    jmp *_g_depthRet\n"
);

static void InstallDepthHook(void) {
    static const unsigned char expect[9] = { 0x8b,0x6c,0x24,0x24, 0x8b,0x08, 0x89,0x4d,0x08 };
    unsigned char* p = (unsigned char*)DEPTH_HOOK_ADDR;
#ifdef LIVE_PATCH
    if (memcmp(p, expect, sizeof(expect)) != 0 && p[0] != 0xE9) return;
#else
    if (memcmp(p, expect, sizeof(expect)) != 0) return;   /* different exe: leave it alone */
#endif
    DWORD old;
    VirtualProtect(p, 9, PAGE_EXECUTE_READWRITE, &old);
    p[0] = 0xE9;
    *(int*)(p + 1) = (int)((unsigned char*)DepthStub - (p + 5));
    p[5] = p[6] = p[7] = p[8] = 0x90;
    VirtualProtect(p, 9, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 9);
}

#ifdef LIVE_PATCH
static DWORD WINAPI DepthToggleThread(LPVOID unused) {
    (void)unused;
    int was = 0;
    for (;;) {
        int down = (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
        if (down && !was && GameHasFocus()) {
            g_depthFix = !g_depthFix;
            Beep(g_depthFix ? 1500 : 400, 80);
        }
        was = down;
        Sleep(20);
    }
    return 0;
}
#endif

/*
 * Crash fix (medium stage). The TMS320C31 DSP emulator calls DebugBreak() as a
 * debug trap when the DSP touches an address with the top bits set, then masks
 * the address and carries on. Without a debugger attached the trap is an
 * unhandled exception and the game closes. Same fix as TeknoParrot/OpenParrot:
 * make DebugBreak a no-op -- here only for radikalb.exe, via its import slot.
 */
#define DEBUGBREAK_IAT_SLOT 0x0047C028

/*
 * Vertex X clamp. After projection the DSP clamps screen x and y to +-8190
 * before storing them as 16-bit values. That limit only matters for y (14-bit
 * field); x is a full signed 16-bit field. Polygons reaching far beyond the
 * sides get a vertex clamped, which bends their edges and opens thin cracks
 * between neighbours -- visible mostly on wide screens. Let x go to +-32766.
 */
static void WidenXClamp(void) {
    struct { DWORD at; unsigned char op0, op1; int from, to; } p[4] = {
        { 0x004097A7, 0x81, 0xFF,  8190,  32766 },   /* cmp edi, 8190  */
        { 0x004097B4, 0xBF, 0x00,  8190,  32766 },   /* mov edi, 8190  */
        { 0x004097BB, 0x81, 0xFF, -8190, -32766 },   /* cmp edi, -8190 */
        { 0x004097C3, 0xBF, 0x00, -8190, -32766 },   /* mov edi, -8190 */
    };
    for (int i = 0; i < 4; i++) {
        unsigned char* c = (unsigned char*)p[i].at;
        int len = p[i].op0 == 0x81 ? 2 : 1;
        if (c[0] != p[i].op0 || (len == 2 && c[1] != p[i].op1)) return;
        if (*(int*)(c + len) != p[i].from) return;     /* different exe: leave it alone */
    }
    for (int i = 0; i < 4; i++) {
        unsigned char* c = (unsigned char*)p[i].at;
        int len = p[i].op0 == 0x81 ? 2 : 1;
        DWORD old;
        VirtualProtect(c + len, 4, PAGE_EXECUTE_READWRITE, &old);
        *(int*)(c + len) = p[i].to;
        VirtualProtect(c + len, 4, old, &old);
    }
    FlushInstructionCache(GetCurrentProcess(), (void*)0x004097A7, 0x22);
}

/*
 * Object view-cone cull. Before drawing an object the DSP rejects it when its
 * view-space position lies outside the 4:3 cone: x > z + r or x < -(z + r)
 * (r = bounding radius; x is pre-scaled so the 4:3 edge is the 45-degree line).
 * On wider screens that drops objects -- e.g. the statue in the square -- that
 * are fully visible in the extra side area. The bound the DSP builds at
 * 0x408602 is replaced by K z + C r, K = hw/288 (the side edge of the wider
 * picture). C is much larger than K: an object whose sphere touches a slanted edge
 * reaches past it by r * sqrt(1 + K^2), and the radius the game gives some
 * objects is smaller than their real size, so those popped in at the sides in
 * curves (worst at 32:9). See CullSetCone.
 */
#define CULL_HOOK_ADDR  0x00408602
#define CULL_HOOK_RET   0x00408610

unsigned g_cullRet   = CULL_HOOK_RET;

void CullStub(void);
__asm__(
    ".globl _CullStub\n"
    "_CullStub:\n"
    "    pushfl\n"                     /* the code after us branches on flags set before */
    "    pushal\n"
    "    call _CullSeen\n"
    "    popal\n"
    "    fsts _g_cr\n"                 /* r (for DropRiskyPolys) */
    "    flds 0x490028\n"              /* z (st1 = r) */
    "    fsts _g_cz\n"
    "    fldz\n"
    "    fcomip %st(1), %st\n"         /* 0 < z ? (centre in front of the camera) */
    "    jae 1f\n"                     /* centre at/behind the camera: keep the stock cone */
    "    fmuls _g_cullK\n"             /* K z */
    "    fld %st(1)\n"
    "    fmuls _g_cullC\n"             /* C r */
    "    faddp\n"
    "    jmp 2f\n"
    "1:  fld %st(1)\n"
    "    fmuls _g_cullB\n"             /* z + B r (the game's own cone: B = 1) */
    "    faddp\n"
    "2:  fstps 0x490024\n"
    /* KNOWN ISSUE (to fix in the DSP): with the camera inside a huge object's
     * sphere (e.g. a building block near the bushes, z 118 r 3821) some of its
     * polygons behind the camera come out badly projected and show a wrong
     * texture for a frame. Excluding z <= r objects fixes that but also cuts
     * walls in the demo square (13 pieces, same z/r and x/(z+r) ranges), so for
     * now the walls win. */
    "    popfl\n"
    "    jmp *_g_cullRet\n"
);

/*
 * Draw distance. In the same routine, objects farther than z = 4000 -- including
 * the track pieces the DSP reads from its own memory -- are dropped when their
 * horizontal distance sqrt(x^2 + z^2) exceeds a per-object limit r' (squared at
 * 0x40867B into 0x490040). That makes the next stretch of map pop in, very
 * visibly at the top of climbs. Scale r' up.
 */
#define DRAW_HOOK_ADDR  0x0040867B
#define DRAW_HOOK_RET   0x00408685
float    g_drawScale = 8.0f;
unsigned g_drawRet   = DRAW_HOOK_RET;

void DrawDistStub(void);
__asm__(
    ".globl _DrawDistStub\n"
    "_DrawDistStub:\n"
    "    fmuls _g_drawScale\n"         /* r' * scale */
    "    fld %st(0)\n"
    "    fmul %st(1), %st\n"
    "    fstps 0x490040\n"             /* (r' * scale)^2 */
    "    jmp *_g_drawRet\n"
);

/*
 * Vertex outcodes. Besides the object cone, the DSP marks every vertex that lies outside the sides of
 * the 4:3 picture (|x| > z * 288 / focal, the factor is built at 0x410B67 and kept at 0x24D21C8; the
 * top and bottom follow from it) and drops polygons whose vertices are all outside the same side: on
 * wide screens walls, ground and buildings ended at the 4:3 edges. With a factor that is not a number
 * no vertex is ever marked; the emulator's own clipping at the (wider) plane bounds does the rest.
 * (The "widescreen" radikalb.exe going around have this code blanked out, to the same effect; the
 * original one by Aaron Giles does not.)
 */
static void RemoveVertexOutcodes(void) {
    static const unsigned char expect[10] = { 0xc7,0x05, 0x0c,0x90,0x49,0x00, 0x00,0x00,0x90,0x43 };
    unsigned char* p = (unsigned char*)0x00410B67;
    if (memcmp(p, expect, sizeof(expect)) != 0) return;   /* different exe: leave it alone */
    DWORD old;
    VirtualProtect(p, 10, PAGE_EXECUTE_READWRITE, &old);
    *(unsigned*)(p + 6) = 0x7FC00000;
    VirtualProtect(p, 10, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 10);
}

static void InstallDrawDistHook(void) {
    static const unsigned char expect[10] = { 0xd9,0xc0, 0xd8,0xc9, 0xd9,0x1d,0x40,0x00,0x49,0x00 };
    unsigned char* p = (unsigned char*)DRAW_HOOK_ADDR;
    if (memcmp(p, expect, sizeof(expect)) != 0) return;
    DWORD old;
    VirtualProtect(p, 10, PAGE_EXECUTE_READWRITE, &old);
    p[0] = 0xE9;
    *(int*)(p + 1) = (int)((unsigned char*)DrawDistStub - (p + 5));
    for (int i = 5; i < 10; i++) p[i] = 0x90;
    VirtualProtect(p, 10, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 10);
}

static void InstallCullHook(void) {
    static const unsigned char expect[14] = { 0xd9,0x05,0x28,0x00,0x49,0x00, 0xd8,0xc1,
                                              0xd9,0x1d,0x24,0x00,0x49,0x00 };
    unsigned char* p = (unsigned char*)CULL_HOOK_ADDR;
#ifdef LIVE_PATCH
    if (memcmp(p, expect, sizeof(expect)) != 0 && p[0] != 0xE9) return;
#else
    if (memcmp(p, expect, sizeof(expect)) != 0) return;   /* different exe: leave it alone */
#endif
    DWORD old;
    VirtualProtect(p, 14, PAGE_EXECUTE_READWRITE, &old);
    p[0] = 0xE9;
    *(int*)(p + 1) = (int)((unsigned char*)CullStub - (p + 5));
    for (int i = 5; i < 14; i++) p[i] = 0x90;
    VirtualProtect(p, 14, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 14);
}

/*
 * Wrong textures on large walls (e.g. a building facade appearing on a tunnel
 * wall, changing with the camera distance). The renderer caches 512x512 windows
 * of the texture memory, each centred on one texture's base. Before creating a
 * window for a texture it reuses ANY cached window (same palette) that contains
 * the polygon's estimated texel rectangle (0x402E48). That estimate is taken at
 * vertices clamped to the screen edges, so for huge, partly off-screen polygons
 * it is wrong and the wall samples outside the borrowed window -> neighbouring
 * texture. (Disabling reuse altogether fixed it but caused stutter: hundreds of
 * extra 512x512 uploads.) The estimate also had a typo: y below the bottom
 * edge was clamped to XMIN instead of YMIN.
 */
/*
 * Fix: compute the rectangle at the REAL vertices. For a perspective-mapped
 * polygon the texel coordinates are extreme at its vertices, so that rectangle
 * always contains every texel the polygon samples and window reuse stays safe
 * (and fast: far fewer texture uploads). The clamped points are used only for
 * this estimate (the GPU texture coordinates come from the real vertices), so
 * we simply skip the clamps: each conditional branch around them (first,
 * middle and last vertex; x and y; min and max) becomes an unconditional jump
 * to the "use the real value" path. That also bypasses the XMIN/YMIN typo.
 */
static void FixTextureCache(void) {
    static const struct { DWORD at; unsigned char op, disp; } j[12] = {
        { 0x0040344A, 0x7A, 0x08 }, { 0x00403463, 0x75, 0x08 }, { 0x00403480, 0x7A, 0x08 }, { 0x00403499, 0x75, 0x08 },
        { 0x004035EB, 0x7A, 0x08 }, { 0x00403607, 0x75, 0x08 }, { 0x0040362A, 0x7A, 0x08 }, { 0x00403646, 0x75, 0x08 },
        { 0x004037DE, 0x7A, 0x0A }, { 0x004037F5, 0x75, 0x08 }, { 0x0040380E, 0x7A, 0x08 }, { 0x00403827, 0x75, 0x08 } };
    for (int i = 0; i < 12; i++) {
        unsigned char* c = (unsigned char*)j[i].at;
        if (c[0] != j[i].op || c[1] != j[i].disp) return;      /* different exe: leave it alone */
    }
    DWORD old;
    VirtualProtect((void*)0x0040344A, 0x403830 - 0x40344A, PAGE_EXECUTE_READWRITE, &old);
    for (int i = 0; i < 12; i++) *(unsigned char*)j[i].at = 0xEB;
    VirtualProtect((void*)0x0040344A, 0x403830 - 0x40344A, old, &old);
    FlushInstructionCache(GetCurrentProcess(), (void*)0x0040344A, 0x403830 - 0x40344A);
}

/*
 * Sky / background coverage. The sky is a grid of constant-depth tiles
 * (z0 = -25.6M), e.g. 20 x 5 tiles of 170 x 250 units, that the DSP places
 * relative to the camera heading. It is wide enough for 4:3 but at some angles
 * one edge of the grid falls inside a 21:9 screen and the sky ends there. The
 * panorama repeats (every 4 tiles = 680 units, and the grid is a multiple of
 * that), so before each frame is rendered we append copies of the whole sky
 * grid shifted by its width / height wherever an edge is visible. They keep
 * the sky's far depth, so they only show where nothing else was drawn.
 */
#define POLY_COUNT   ((volatile unsigned*)0x06578168)
#define POLY_LIST    ((unsigned*)0x07578240)
#define POLY_CAP     0x14000u                /* list buffer ends at 0x075CA2C0 */
#define RENDER_FUNC  0x00403240
#define RENDER_CALL  0x0040837C

static int SkyShiftPoly(unsigned* dst, const unsigned* src, unsigned len, int dx, int dy) {
    memcpy(dst, src, len * 4);
    float* h = (float*)dst;
    h[7] -= h[2] * dx + h[1] * dy;           /* v plane origin   */
    h[8] -= h[4] * dx + h[3] * dy;           /* 1/z plane origin */
    h[9] -= h[6] * dx + h[5] * dy;           /* u plane origin   */
    for (unsigned j = 13; j < len; j += 2) {
        unsigned w = dst[j];
        int x = (short)(w >> 16) + dx;
        int y = ((int)((w & 0x3fff) << 18) >> 18) + dy;
        if (x < -32766 || x > 32766 || y < -8190 || y > 8190) return 0;
        dst[j] = ((unsigned)x << 16) | (w & 0xC000) | ((unsigned)y & 0x3fff);
    }
    return 1;
}

/* the names of the list's polygons (see FaceSeen) */
static unsigned g_faceAt[POLY_CAP + 64];
static void FaceShift(unsigned n, unsigned add) {           /* something was put at the start of the list */
    if (n + add > POLY_CAP) return;
    memmove(g_faceAt + add, g_faceAt, n * sizeof g_faceAt[0]); memset(g_faceAt, 0, add * sizeof g_faceAt[0]);
}

static void ExtendSky(void) {
    unsigned n = *POLY_COUNT, i = 0, nsky = 0;
    unsigned* L = POLY_LIST;
    static unsigned start[512], len[512];
    int minx = 99999, maxx = -99999, miny = 99999, maxy = -99999;
    if (n < 15 || n > POLY_CAP) return;
    /* The background layer is the OPENING run of the list made of flat 2D
     * rectangles at sky depth: constant 1/z, texture axis-aligned (u depends
     * only on x, v only on y), 4 vertices on an axis-aligned rectangle. That is
     * the race sky grid and the menu backgrounds (circuit / biker select, name
     * entry...). Cut-scene 3D objects never match, so they are left alone. */
    while (i + 13 < n && nsky < 512) {
        unsigned j = i + 13;
        for (;;) {
            if (j >= n) return;                              /* malformed: leave the frame alone */
            unsigned w = L[j]; j += 2;
            if (((w >> 1) ^ w) & 0x4000) break;
        }
        const float* hf = (const float*)L + i;
        if (!(hf[0] < -1.0e6f && hf[3] == 0.0f && hf[4] == 0.0f && hf[5] == 0.0f && hf[2] == 0.0f && j - i == 13 + 8))
            break;
        int tx0 = 99999, tx1 = -99999, ty0 = 99999, ty1 = -99999, onEdge = 1;
        for (unsigned k = i + 13; k < j; k += 2) {
            int x = (short)(L[k] >> 16), y = (int)((L[k] & 0x3fff) << 18) >> 18;
            if (x < tx0) tx0 = x; if (x > tx1) tx1 = x;
            if (y < ty0) ty0 = y; if (y > ty1) ty1 = y;
        }
        for (unsigned k = i + 13; k < j; k += 2) {
            int x = (short)(L[k] >> 16), y = (int)((L[k] & 0x3fff) << 18) >> 18;
            if ((x != tx0 && x != tx1) || (y != ty0 && y != ty1)) onEdge = 0;
        }
        if (!onEdge) break;
        if (tx0 < minx) minx = tx0; if (tx1 > maxx) maxx = tx1;
        if (ty0 < miny) miny = ty0; if (ty1 > maxy) maxy = ty1;
        start[nsky] = i; len[nsky] = j - i; nsky++;
        i = j;
    }
    if (!nsky) return;
    {   /* test (RB_SKYLOG=<file>): the background layers, when they change */
        static HANDLE f = (HANDLE)-2; static unsigned lastSig;
        if (f == (HANDLE)-2) { char p[MAX_PATH]; f = NULL; if (GetEnvironmentVariableA("RB_SKYLOG", p, sizeof p)) f = CreateFileA(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL); if (f == INVALID_HANDLE_VALUE) f = NULL; }
        if (f) {
            unsigned sig = nsky * 2654435761u ^ (unsigned)(minx * 31 + maxx * 17 + miny * 7 + maxy);
            for (unsigned p = 0; p < nsky; p++) sig = sig * 33 ^ (L[start[p] + 11] & 0x1ffffff);
            if (sig != lastSig) {
                char line[512]; DWORD w2; int len = wsprintfA(line, "%u n %u x %d..%d y %d..%d pal %u bases", GetTickCount(), nsky, minx, maxx, miny, maxy, L[start[0] + 10] & 0x7f);
                for (unsigned p = 0; p < nsky && p < 12; p++) len += wsprintfA(line + len, " %x", L[start[p] + 11] & 0x1ffffff);
                line[len++] = '\r'; line[len++] = '\n'; WriteFile(f, line, len, &w2, NULL); lastSig = sig;
            }
        }
    }
    /* never repeat the boot test pattern (Gaelco colour bars) */
    for (unsigned p = 0; p < nsky; p++) {
        unsigned t = L[start[p] + 11] & 0x1ffffff;
        if (t == 0x10e0c1f || t == 0x10e0cdf || t == 0x10e0d9f) return;
    }
    int gw = maxx - minx, gh = maxy - miny;
    float hw = *PLANE_XMAX + 2.0f, hh = *PLANE_YMAX + 2.0f;
    if (gw < 128 || gh < 128) return;
    {   /* The attract pictures (title, the bikers' silhouettes, the power-ups: palette 63,
           exactly the 4:3 screen) are one picture, not a pattern: shown once, the sides
           filled with the colour of their edge (black, or the green behind the bikers) */
        int pic = minx == -288 && maxx == 288;
        for (unsigned p = 0; p < nsky && pic; p++)
            if ((L[start[p] + 10] & 0x7f) != 63 || (L[start[p] + 11] & 0x1ffffff) >> 12 < 0x1600) pic = 0;
        if (pic) {
            static unsigned tmp2[512 * 21 * 2];
            unsigned add = 0; int ex = (int)hw + 2;
            if (ex <= 288) return;
            for (unsigned p = 0; p < nsky; p++) {
                const unsigned* s = L + start[p];
                for (int side = 0; side < 2; side++) {
                    int tx0 = 99999, tx1 = -99999;
                    for (unsigned k = 13; k < len[p]; k += 2) { int x = (short)(s[k] >> 16); if (x < tx0) tx0 = x; if (x > tx1) tx1 = x; }
                    if (side == 0 ? tx0 != minx : tx1 != maxx) continue;
                    if (n + add + len[p] > POLY_CAP || add + len[p] > sizeof(tmp2) / 4) break;
                    unsigned* d = tmp2 + add; memcpy(d, s, len[p] * 4);
                    float* h = (float*)d;
                    {   /* the title's X dropping in: the picture cuts its ring at the 4:3 edge. Black there,
                           and the rest of the ring (and of a leg) drawn in its own red */
                        unsigned t = s[11] & 0x1ffffff; int big = t == 0x1a15492 || t == 0x1aed492, mid = t == 0x1a155d2 || t == 0x1aed5d2;
                        if (side == 1 && (big || mid)) {
                            int upper = (t >> 12) < 0x1a80;
                            float yk = upper ? 150.0f : -10.0f;
                            h[9] += h[6] * 287.5f; h[6] = 0; h[7] += h[1] * yk; h[1] = 0;
                            for (unsigned k = 13; k < len[p]; k += 2) if ((short)(d[k] >> 16) == tx1) d[k] = ((unsigned)ex << 16) | (d[k] & 0xFFFF); else d[k] = ((unsigned)maxx << 16) | (d[k] & 0xFFFF);
                            add += len[p];
                            if (upper) continue;                         /* (after both halves' black) */
                            float cx = big ? 187.5f : 187.0f, cy = big ? -100.5f : -110.0f, R = big ? 182.2f : 135.2f, r = big ? 155.6f : 115.4f, yr = big ? -191.0f : -35.0f;
                            float a0 = acosf((286 - cx) / R);
                            for (int g = 0; g <= 14; g++) {
                                int X[4], Y[4];
                                if (g == 14) {                           /* the end of the leg */
                                    static const int lx[4] = { 286, 314, 294, 286 }, ly[4] = { -177, -198, -260, -260 };
                                    if (!big) break;
                                    memcpy(X, lx, sizeof X); memcpy(Y, ly, sizeof Y);
                                } else {
                                    float a = a0 - 2 * a0 * g / 14, b = a0 - 2 * a0 * (g + 1) / 14;
                                    X[0] = (int)floorf(cx + R * cosf(a) + 0.5f); Y[0] = (int)floorf(cy + R * sinf(a) + 0.5f);
                                    X[1] = (int)floorf(cx + R * cosf(b) + 0.5f); Y[1] = (int)floorf(cy + R * sinf(b) + 0.5f);
                                    X[2] = (int)floorf(cx + r * cosf(b) + 0.5f); Y[2] = (int)floorf(cy + r * sinf(b) + 0.5f);
                                    X[3] = (int)floorf(cx + r * cosf(a) + 0.5f); Y[3] = (int)floorf(cy + r * sinf(a) + 0.5f);
                                }
                                if (n + add + len[p] > POLY_CAP || add + len[p] > sizeof(tmp2) / 4) break;
                                unsigned* q = tmp2 + add; memcpy(q, s, len[p] * 4); float* qh = (float*)q;
                                qh[9] += qh[6] * 287.5f; qh[6] = 0; qh[7] += qh[1] * yr; qh[1] = 0;
                                for (int c = 0; c < 4; c++) q[13 + 2 * c] = ((unsigned)X[c] << 16) | (q[13 + 2 * c] & 0xC000) | ((unsigned)Y[c] & 0x3FFF);
                                add += len[p];
                            }
                            continue;
                        }
                    }
                    float xe = side == 0 ? minx + 0.5f : maxx - 0.5f;     /* the edge column of the picture */
                    h[9] += h[6] * xe; h[6] = 0.0f;
                    for (unsigned k = 13; k < len[p]; k += 2) {
                        int x = (short)(d[k] >> 16);
                        int nx = side == 0 ? (x == tx0 ? -ex : minx) : (x == tx1 ? ex : maxx);
                        d[k] = ((unsigned)nx << 16) | (d[k] & 0xFFFF);
                    }
                    add += len[p];
                }
            }
            if (add) { memmove(L + add, L, n * 4); memcpy(L, tmp2, add * 4); *POLY_COUNT = n + add; FaceShift(n, add); }
            return;
        }
    }
    /* how many copies are needed on each side */
    int nL = 0, nR = 0, nT = 0, nB = 0;
    while (nL < 6 && minx - nL * gw > -hw) nL++;
    while (nR < 6 && maxx + nR * gw < hw) nR++;
    while (nT < 6 && miny - nT * gh > -hh) nT++;
    while (nB < 6 && maxy + nB * gh < hh) nB++;
    if (!(nL | nR | nT | nB)) return;
    /* These layers are drawn without a depth test, so they must come FIRST in
     * the list (everything else paints over them): build the copies aside and
     * insert them at the start. */
    static unsigned tmp[0x8000];
    unsigned add = 0;
    for (int sy = -nT; sy <= nB; sy++) {
        for (int sx = -nL; sx <= nR; sx++) {
            if (!sx && !sy) continue;
            for (unsigned p = 0; p < nsky; p++) {
                if (add + len[p] > sizeof(tmp) / 4 || n + add + len[p] > POLY_CAP) goto done;
                if (SkyShiftPoly(tmp + add, L + start[p], len[p], sx * gw, sy * gh)) add += len[p];
            }
        }
    }
done:
    if (!add) return;
    memmove(L + add, L, n * 4);
    memcpy(L, tmp, add * 4);
    *POLY_COUNT = n + add; FaceShift(n, add);
}

/*
 * Broken polygons. Some very near side objects that only the widened view cone
 * lets through contain vertices the DSP cannot project; they come out at exactly
 * (0,0), the screen centre, turning e.g. a building face into a huge triangle
 * fan with its texture read far outside its area (seen as grey blocks over a
 * hedge). A real polygon practically never has two vertices exactly at the
 * centre, so collapse those to a point: they then draw nothing.
 */
static void DropBrokenPolys(void) {
    unsigned n = *POLY_COUNT, i = 0;
    unsigned* L = POLY_LIST;
    const float* F = (const float*)L;
    if (n < 15 || n > POLY_CAP) return;
    while (i + 13 < n) {
        unsigned j = i + 13, zeros = 0;
        int badDepth = 0;
        float umin = 1e30f, umax = -1e30f, vmin = 1e30f, vmax = -1e30f;
        for (;;) {
            if (j >= n) return;
            unsigned w = L[j]; j += 2;
            int x = (short)(w >> 16), y = (int)((w & 0x3fff) << 18) >> 18;
            if ((w & 0xFFFF3FFF) == 0) zeros++;
            /* texel coordinates at this vertex from the polygon's own planes */
            float ooz = F[i + 3] * y + F[i + 4] * x + F[i + 8];
            if (ooz <= 0.0f) badDepth = 1;
            else {
                float u = (F[i + 5] * y + F[i + 6] * x + F[i + 9]) / ooz;
                float v = (F[i + 1] * y + F[i + 2] * x + F[i + 7]) / ooz;
                if (u < umin) umin = u; if (u > umax) umax = u;
                if (v < vmin) vmin = v; if (v > vmax) vmax = v;
            }
            if (((w >> 1) ^ w) & 0x4000) break;
        }
        /* A vertex at exactly (0,0) is either a real one (small detail at the
         * screen centre: texels close to the other vertices) or one the DSP
         * failed to project: then its depth is invalid or its texels lie far
         * outside the texture (> 256, beyond the cache window) -> drop. */
        if (zeros && F[i] > 0.0f
            && (zeros >= 2 || badDepth || umax - umin > 256.0f || vmax - vmin > 256.0f))
            for (unsigned k = i + 13; k < j; k += 2) L[k] &= 0x0000C000;   /* all vertices -> (0,0), keep end flag */
        i = j;
    }
}

/*
 * Broken polygons of objects that only the widened view lets in (e.g. a
 * building's grey blocks flashing over the hedges on the medium circuit). When
 * the camera is inside a huge object's bounding sphere, the DSP builds some of its
 * polygons from vertices that are too near or behind the camera, which it cannot
 * project: they come out with impossible corners. The arcade view never accepted
 * such objects (they are off to the side), so it never showed this.
 * When the DSP accepts an object (0x40874F) we note whether the camera is inside
 * its bounding sphere (z <= r) and where its polygons start in the list. Before the frame is
 * drawn, only THEIR polygons with an impossible corner (depth <= 0 at a vertex, a
 * corner at the exact centre, or texels > 512 apart) are emptied. Walls and
 * everything else stay as they are.
 */
#define RISKY_MAX 256
float g_cz, g_cr;                          /* z and radius of the object being tested (CullStub) */
static unsigned g_riskStart[RISKY_MAX], g_riskEnd[RISKY_MAX], g_riskN;
static int g_riskOpen;
unsigned g_acceptRet = 0x0040875B;
static unsigned g_riskyDropped;            /* test counter */

/* C: measured in races at 21:9 and 32:9, objects drawn on the picture needed up
   to C = 12 (a sphere alone needs sqrt(1 + K^2) = 2.0 / 2.8); 16 lets them all in,
   and costs only a handful of extra objects per frame (at most 17 seen) */
static float g_cullCNormal = 16.0f;
/* B: pieces of wall and road right beside the bike have their centre behind the camera while their front half
   is still in the picture; the 4:3 cone (B = 1) dropped them for some frames at 16:9 and wider (needed up to
   1.03 in a short race, 1.66 for a sphere that just touches the edge; radii are often too small). Far
   objects of radius 200 that need 30 and more are not really in the picture: never let in. */
static float g_cullBNormal = 3.0f;
static void CullSetCone(void) {
    if (g_cullTest) { g_cullK = g_cullC = g_cullB = 60.0f; return; }   /* let everything in front through, see CullTestScan */
    { static int init; char e[16]; if (!init) { init = 1; if (GetEnvironmentVariableA("RB_CULLB", e, sizeof e)) g_cullBNormal = (float)atof(e); } }
    g_cullK = g_cullScale; g_cullC = g_cullCNormal; g_cullB = g_cullScale > 1.0f ? g_cullBNormal : 1.0f;
}

/* test (RB_CULLTEST=<file>): with the cone wide open, objects the normal cone
   (K = hw/288, C = given) would have dropped are noted; before drawing, those
   with a polygon on the picture are written out with the C they would need */
#define XT_MAX 256
static unsigned g_xtStart[XT_MAX], g_xtEnd[XT_MAX], g_xtN; static int g_xtOpen;
static float g_xtX[XT_MAX], g_xtZ[XT_MAX], g_xtR[XT_MAX];

void __cdecl CullSeen(void) {             /* a new object is being tested: the previous one ended */
    if (g_riskOpen) { g_riskEnd[g_riskN - 1] = *POLY_COUNT; g_riskOpen = 0; }
    if (g_xtOpen) { g_xtEnd[g_xtN - 1] = *POLY_COUNT; g_xtOpen = 0; }
}

static void CullTestNote(void) {
    float x = *(volatile float*)0x499004, k = g_cullScale;
    if ((g_cz > 0.0f ? fabsf(x) > k * g_cz + g_cullCNormal * g_cr : fabsf(x) > g_cz + g_cullBNormal * g_cr) && g_xtN < XT_MAX) {
        g_xtStart[g_xtN] = *POLY_COUNT; g_xtEnd[g_xtN] = 0xFFFFFFFF;
        g_xtX[g_xtN] = x; g_xtZ[g_xtN] = g_cz; g_xtR[g_xtN] = g_cr; g_xtN++; g_xtOpen = 1;
    }
}

static void CullTestScan(void) {
    static HANDLE f = (HANDLE)-2; static unsigned frame;
    if (f == (HANDLE)-2) {
        char p[MAX_PATH]; f = NULL;
        if (GetEnvironmentVariableA("RB_CULLTEST", p, sizeof p)) f = CreateFileA(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
        if (f == INVALID_HANDLE_VALUE) f = NULL;
    }
    unsigned nx = g_xtN; g_xtN = 0; g_xtOpen = 0;
    if (!f) return;
    frame++;
    unsigned n = *POLY_COUNT; unsigned* L = POLY_LIST;
    if (n > POLY_CAP) return;
    int hw = (int)*PLANE_XMAX, hh = (int)*PLANE_YMAX, vis = 0;
    for (unsigned o = 0; o < nx; o++) {
        unsigned i = g_xtStart[o], e = g_xtEnd[o] < n ? g_xtEnd[o] : n, polys = 0, on = 0;
        while (i + 13 < e) {
            unsigned j = i + 13; int x0 = 99999, x1 = -99999, y0 = 99999, y1 = -99999;
            for (;;) {
                if (j >= e) break;
                unsigned w = L[j]; j += 2;
                int x = (short)(w >> 16), y = (int)((w & 0x3fff) << 18) >> 18;
                if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y;
                if (((w >> 1) ^ w) & 0x4000) break;
            }
            polys++;
            if (x1 > x0 && x1 > -hw && x0 < hw && y1 > -hh && y0 < hh) on++;
            i = j;
        }
        if (on) {
            char line[160]; DWORD w2; vis++;
            float k = g_cullScale, need = (fabsf(g_xtX[o]) - (g_xtZ[o] > 0 ? k : 1) * g_xtZ[o]) / g_xtR[o];
            int len = wsprintfA(line, "f%u x %d z %d r %d need C %d.%02d (sqrt %d.%02d) polys %u on %u\r\n", frame,
                                (int)g_xtX[o], (int)g_xtZ[o], (int)g_xtR[o], (int)need, (int)(need * 100) % 100,
                                (int)sqrtf(1 + k * k), (int)(sqrtf(1 + k * k) * 100) % 100, polys, on);
            WriteFile(f, line, len, &w2, NULL);
        }
    }
    if (!(frame % 60)) { char line[64]; DWORD w2; int len = wsprintfA(line, "f%u extra objects %u (on screen %d)\r\n", frame, nx, vis); WriteFile(f, line, len, &w2, NULL); }
}

/* Which face of the model ROM each polygon of the list is (the explosions' last model is left out by it).
   The DSP notes the header of every face it starts on (0x40F8F5): its address in the model ROM is the
   face's name. */
unsigned g_faceRet = 0x0040F8FA;
void __cdecl FaceSeen(unsigned ar0) {
    unsigned at = *POLY_COUNT;
    if (at < POLY_CAP) g_faceAt[at] = ar0 & 0xffffff;
}
void FaceStub(void);
__asm__(
    ".globl _FaceStub\n"
    "_FaceStub:\n"                         /* replaces: and eax,7 ; mov esi,ecx (edx = AR0, past the header) */
    "    pushal\n"
    "    pushl %edx\n"
    "    call _FaceSeen\n"
    "    addl $4, %esp\n"
    "    popal\n"
    "    andl $7, %eax\n"
    "    movl %ecx, %esi\n"
    "    jmp *_g_faceRet\n"
);

void __cdecl ObjectAccepted(void) {
    unsigned at = *POLY_COUNT;
    if (g_riskOpen) { g_riskEnd[g_riskN - 1] = at; g_riskOpen = 0; }   /* the previous risky object ends here */
    if (g_xtOpen) { g_xtEnd[g_xtN - 1] = at; g_xtOpen = 0; }
    if (g_cullTest) CullTestNote();
    if (g_cz <= g_cr && g_riskN < RISKY_MAX) {               /* the camera is inside its bounding sphere */
        g_riskStart[g_riskN] = at; g_riskEnd[g_riskN] = 0xFFFFFFFF; g_riskN++; g_riskOpen = 1;
    }
}

void AcceptStub(void);
__asm__(
    ".globl _AcceptStub\n"
    "_AcceptStub:\n"                       /* replaces: mov eax,[0x95f1704] ; test eax,eax ; mov [0x490038],eax */
    "    pushal\n"
    "    call _ObjectAccepted\n"
    "    popal\n"
    "    movl 0x95f1704, %eax\n"
    "    testl %eax, %eax\n"
    "    movl %eax, 0x490038\n"
    "    jmp *_g_acceptRet\n"
);

static void InstallRiskyObjects(void) {
    static const unsigned char e[12] = { 0xa1,0x04,0x17,0x5f,0x09, 0x85,0xc0, 0xa3,0x38,0x00,0x49,0x00 };
    unsigned char* p = (unsigned char*)0x0040874F;
    if (memcmp(p, e, 12)) return;                             /* different exe: leave it alone */
    DWORD old;
    VirtualProtect(p, 12, PAGE_EXECUTE_READWRITE, &old);
    p[0] = 0xE9; *(int*)(p + 1) = (int)((unsigned char*)AcceptStub - (p + 5)); memset(p + 5, 0x90, 7);
    VirtualProtect(p, 12, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 12);
    static const unsigned char f[5] = { 0x83,0xe0,0x07, 0x8b,0xf1 };
    p = (unsigned char*)0x0040F8F5;
    if (memcmp(p, f, 5)) return;
    VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old);
    p[0] = 0xE9; *(int*)(p + 1) = (int)((unsigned char*)FaceStub - (p + 5));
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
}

/* One wall of the block behind the hedges of the first circuit (texels 0..250, -95..0) comes out, for
   single frames, with its near corners on the other side of its far edge: the polygon looks sound, but goes
   on far outside its own piece of texture, over the hedges. (The same test learned for every texture
   took sound walls away: pieces of one texture differ in size.) */
static void DropRiskyPolys(void) {
    unsigned n = *POLY_COUNT, i = 0, r = 0;
    unsigned* L = POLY_LIST; const float* F = (const float*)L;
    unsigned nr = g_riskN;
    g_riskN = 0; g_riskOpen = 0;                              /* next frame starts afresh */
    if (n < 15 || n > POLY_CAP) return;
    while (i + 13 < n) {
        unsigned j = i + 13, zeros = 0; float grad = 0; int bad = 0, x0 = 99999, x1 = -99999, y0 = 99999, y1 = -99999;
        float umin = 1e30f, umax = -1e30f, vmin = 1e30f, vmax = -1e30f;
        for (;;) {
            if (j >= n) return;
            unsigned w = L[j]; j += 2;
            int x = (short)(w >> 16), y = (int)((w & 0x3fff) << 18) >> 18;
            if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y;
            if ((w & 0xFFFF3FFF) == 0) zeros++;
            float ooz = F[i + 3] * y + F[i + 4] * x + F[i + 8];
            if (ooz <= 0.0f) bad = 1;
            else {
                float u = (F[i + 5] * y + F[i + 6] * x + F[i + 9]) / ooz, v = (F[i + 1] * y + F[i + 2] * x + F[i + 7]) / ooz;
                if (u < umin) umin = u; if (u > umax) umax = u; if (v < vmin) vmin = v; if (v > vmax) vmax = v;
                /* (how far a texel may be out because corners are whole units) */
                float g = (fabsf(F[i + 6] - u * F[i + 4]) + fabsf(F[i + 5] - u * F[i + 3]) + fabsf(F[i + 2] - v * F[i + 4]) + fabsf(F[i + 1] - v * F[i + 3])) / ooz;
                if (g > grad) grad = g;
            }
            if (((w >> 1) ^ w) & 0x4000) break;
        }
        while (r < nr && i >= g_riskEnd[r]) r++;
        /* - every corner behind the camera: it cannot be on screen;
           - some corners behind, or texels absurdly far apart: only when the polygon has
             become huge (> 300 units), as the broken ones do; a near polygon that is
             merely long (a stretch of road under the camera) stays.
           (Tiny far polygons get such values from rounding alone and are left alone.) */
        int allBehind = umax < umin, huge = x1 - x0 > 300 || y1 - y0 > 300, risky = r < nr && i >= g_riskStart[r], outside = 0;
        if ((L[i + 11] & 0x1ffffff) == 0x25FE0A && (L[i + 10] & 0x7f) == 115 && !allBehind && !zeros) {
            float m = 4.0f + 2.0f * grad; if (m > 25) m = 25;
            outside = umin < -m || umax > 275 || vmin < -95 - m || vmax > m;
        }
        /* the exhaust flames (117 x 36 texels): the game sometimes sends a few with ruined
           corners (one behind the camera, texels hundreds away), which show as orange
           streaks on the ground beside the rider for one frame */
        unsigned fb = L[i + 11] & 0x1ffffff;
        if ((fb == 0x2CE5C6 || fb == 0x2AC5C6) && (L[i + 10] & 0x7f) == 85 && F[i] > 0.0f
            && (bad || umax - umin > 250.0f || vmax - vmin > 120.0f)) outside = 1;
        /* the last model of the explosions (model ROM 4743C8-47451A, two frames): the ring flattened on
           the ground with the white end of its texture, a white band or, near the camera, a white
           shard; the explosion ends with the fire before it */
        if (g_faceAt[i] >= 0x4743C0 && g_faceAt[i] < 0x474528 && F[i] > 0.0f) outside = 1;
        if (outside || (risky && F[i] > 0.0f
            && ((allBehind && (x1 - x0 > 24 || y1 - y0 > 24))
                || (huge && (bad || umax - umin > 512.0f || vmax - vmin > 512.0f))))) {
            static HANDLE lf = (HANDLE)-2;                      /* test: RB_RISKLOG=<file> */
            if (lf == (HANDLE)-2) { char p[MAX_PATH]; lf = NULL; if (GetEnvironmentVariableA("RB_RISKLOG", p, sizeof p)) lf = CreateFileA(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL); if (lf == INVALID_HANDLE_VALUE) lf = NULL; }
            if (lf) {
                char line[400]; int o = wsprintfA(line, "tex %07x bad %d zeros %u out %d uv %d..%d %d..%d span %d :", L[i + 11] & 0x1ffffff, bad, zeros, outside, (int)umin, (int)umax, (int)vmin, (int)vmax,
                                                  (int)(umax - umin > vmax - vmin ? umax - umin : vmax - vmin));
                for (unsigned k = i + 13; k < j && o < 360; k += 2) o += wsprintfA(line + o, " %d,%d", (short)(L[k] >> 16), (int)((L[k] & 0x3fff) << 18) >> 18);
                line[o++] = '\r'; line[o++] = '\n'; DWORD w2; WriteFile(lf, line, o, &w2, NULL);
            }
            for (unsigned k = i + 13; k < j; k += 2) L[k] &= 0x0000C000;   /* all vertices -> (0,0): draws nothing */
            g_riskyDropped++;
        }
        i = j;
    }
}

static void SxTick(void);
static void SxCapture(const unsigned char* src, DWORD bytes);
static int g_sxFast;                     /* extraction: run the sound CPU as fast as possible */
static int g_sxAuto;

/* test: RB_POLYLOG=<file> writes every suspicious polygon (vertex at the centre,
   impossible depth, texels far apart) with the frame number */
static void PolyLog(void) {
    static HANDLE f = (HANDLE)-2; static unsigned frame;
    if (f == (HANDLE)-2) {
        char p[MAX_PATH]; f = NULL;
        if (GetEnvironmentVariableA("RB_POLYLOG", p, sizeof p)) f = CreateFileA(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
        if (f == INVALID_HANDLE_VALUE) f = NULL;
    }
    if (!f) return;
    frame++;
    unsigned n = *POLY_COUNT, i = 0, idx = 0; unsigned* L = POLY_LIST; const float* F = (const float*)L;
    if (n < 15 || n > POLY_CAP) return;
    while (i + 13 < n) {
        unsigned j = i + 13, zeros = 0, nv = 0; int bad = 0, vx[16], vy[16];
        float umin = 1e30f, umax = -1e30f, vmin = 1e30f, vmax = -1e30f;
        for (;;) {
            if (j >= n) return;
            unsigned w = L[j]; j += 2;
            int x = (short)(w >> 16), y = (int)((w & 0x3fff) << 18) >> 18;
            if (nv < 16) { vx[nv] = x; vy[nv] = y; } nv++;
            if ((w & 0xFFFF3FFF) == 0) zeros++;
            float ooz = F[i + 3] * y + F[i + 4] * x + F[i + 8];
            if (ooz <= 0.0f) bad = 1;
            else {
                float u = (F[i + 5] * y + F[i + 6] * x + F[i + 9]) / ooz, v = (F[i + 1] * y + F[i + 2] * x + F[i + 7]) / ooz;
                if (u < umin) umin = u; if (u > umax) umax = u; if (v < vmin) vmin = v; if (v > vmax) vmax = v;
            }
            if (((w >> 1) ^ w) & 0x4000) break;
        }
        int span = (int)(umax - umin > vmax - vmin ? umax - umin : vmax - vmin);
        if (!(frame % 300) && !idx) { char line[96]; DWORD w2; int o2 = wsprintfA(line, "f%u risky polygons emptied so far: %u\r\n", frame, g_riskyDropped); WriteFile(f, line, o2, &w2, NULL); }
        if (F[i] > 0.0f && (zeros || bad || span > 512)) {
            char line[512]; int o = wsprintfA(line, "f%u p%u tex %07x z0 %d zeros %u bad %d span %d :", frame, idx, L[i + 11] & 0x1ffffff,
                                              (int)F[i], zeros, bad, span);
            for (unsigned k = 0; k < nv && k < 16; k++) o += wsprintfA(line + o, " %d,%d", vx[k], vy[k]);
            line[o++] = '\r'; line[o++] = '\n';
            DWORD w2; WriteFile(f, line, o, &w2, NULL);
        }
        i = j; idx++;
    }
}

/* test: RB_POLYDUMP=<file>: whole records (header + vertex words) of polygons with
   a vertex where the 1/z plane is <= 0, plus the projection constants */
static void PolyDump(void) {
    static HANDLE f = (HANDLE)-2; static unsigned frame, written;
    if (f == (HANDLE)-2) {
        char p[MAX_PATH]; f = NULL;
        if (GetEnvironmentVariableA("RB_POLYDUMP", p, sizeof p)) f = CreateFileA(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
        if (f == INVALID_HANDLE_VALUE) f = NULL;
    }
    if (!f || written > 20000) return;
    frame++;
    unsigned n = *POLY_COUNT, i = 0; unsigned* L = POLY_LIST; const float* F = (const float*)L;
    if (n < 15 || n > POLY_CAP) return;
    while (i + 13 < n) {
        unsigned j = i + 13; int bad = 0;
        for (;;) {
            if (j >= n) return;
            unsigned w = L[j]; j += 2;
            int x = (short)(w >> 16), y = (int)((w & 0x3fff) << 18) >> 18;
            if (F[i + 3] * y + F[i + 4] * x + F[i + 8] <= 0.0f) bad = 1;
            if (((w >> 1) ^ w) & 0x4000) break;
        }
        if (bad && F[i] > 0.0f) {
            DWORD rec[3 + 96], k = 0, wr;
            rec[k++] = frame; rec[k++] = j - i;
            float c[2] = { *(float*)0x024D21C4u, *(float*)0x024D21C8u }; memcpy(rec + k, c, 4); k++;
            for (unsigned q = i; q < j && k < 3 + 96; q++) rec[k++] = L[q];
            DWORD hdr = k; WriteFile(f, &hdr, 4, &wr, NULL); WriteFile(f, rec, k * 4, &wr, NULL);
            written++;
        }
        i = j;
    }
}

static const short* PmPatchRect(unsigned tex, unsigned* real, unsigned* pal);   /* ps1mod.c */
static int PmLabel(void* ctx, void* atlas, const float* F, const unsigned* W, float* vx, float* vy, unsigned k, float xmax, float* a, float* b, float* cc, unsigned* d, float* e);
static void PmPalUpload(void* ctx, void* pal);
static void PmApplyAtlas(void* ctx, void* atlas);    /* ps1mod.c */
static void PmSelectFrame(void);   /* ps1mod.c */
#include "native.c"
#include "savestate.c"
#include "ps1mod.c"
static void SsMenuFrame(void);          /* ssmenu.c */
static void FreePlayFrame(void);

static void __cdecl RenderWrapper(void) {
    SsTick();
    SxTick();
    if (g_cullTest) CullTestScan();
    DropRiskyPolys();
    DropBrokenPolys();
    PolyDump();
    PolyLog();
    FreePlayFrame();                             /* input_launcher.c */
    PmSelectFrame();                             /* select screens: timer held and hidden (ps1mod.c) */
    HudScale();                                  /* (before the sky is repeated: a 4:3 menu background must still look 4:3) */
    ExtendSky();
    /* frame log ([Debug] FrameLog=1 -> radikalb_frames.log, or RB_FRAMELOG=<file>): each frame that
       came late, and where its time went (the game's emulation, our drawing, the 60 fps wait,
       the screen's vsync) */
    static HANDLE flog = (HANDLE)-2; static LARGE_INTEGER fq, tEnter0, tExit0, tPace0, tPace1, tPres1;
    LARGE_INTEGER tEnter; QueryPerformanceCounter(&tEnter);
    if (flog == (HANDLE)-2) {
        char p[MAX_PATH], *q; flog = NULL; QueryPerformanceFrequency(&fq);
        if (!GetEnvironmentVariableA("RB_FRAMELOG", p, sizeof p)) {
            GetModuleFileNameA(NULL, p, MAX_PATH); q = strrchr(p, '\\'); strcpy(q ? q + 1 : p, "radikalb_fix.ini");
            if (GetPrivateProfileIntA("Debug", "FrameLog", 0, p)) strcpy(q ? q + 1 : p, "radikalb_frames.log"); else p[0] = 0;
        }
        if (p[0]) { flog = CreateFileA(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL); if (flog == INVALID_HANDLE_VALUE) flog = NULL; }
    }
    if (flog && tEnter0.QuadPart) {
        #define US(a, b) (int)(((b).QuadPart - (a).QuadPart) * 1000000 / fq.QuadPart)
        int total = US(tEnter0, tEnter);
        static int minUs = -1; if (minUs < 0) { char e[16]; minUs = GetEnvironmentVariableA("RB_FRAMEMIN", e, sizeof e) ? atoi(e) : 20000; }
        if (total > minUs) {
            char m[160]; DWORD w;
            int l = wsprintfA(m, "%u frame %d us: game %d, drawing %d, 60fps wait %d, vsync %d, after %d\r\n", GetTickCount(), total,
                              US(tExit0, tEnter), tPace0.QuadPart ? US(tEnter0, tPace0) : -1, tPace0.QuadPart ? US(tPace0, tPace1) : -1,
                              tPace0.QuadPart ? US(tPace1, tPres1) : -1, tPace0.QuadPart ? US(tPres1, tExit0) : -1);
            WriteFile(flog, m, l, &w, NULL);
        }
    }
    if (g_texRepN) TexPending();
    TexPalWatch();
    TexMapTick();
    TexExtractTick();
    if (g_natOn) NatHookPresent();
    SsMenuFrame();                               /* the save-state menu, when asked for (the game waits) */
    g_natActive = g_natOn && NatFrame();
    if (!g_natActive) {                                /* our renderer, or the emulator's */
        ((void (__cdecl*)(void))RENDER_FUNC)();
        if (!(g_sxFast & 2) && !GetEnvironmentVariableA("RB_OLDPACE", NULL, 0)) { *EMU_NO_FRAME_LIMIT = 1; FramePace(60); }
    }
    tEnter0 = tEnter; tPace0 = g_tPace0; tPace1 = g_tPace1; tPres1 = g_tPres1; g_tPace0.QuadPart = 0;
    int n = g_bandN;
    void** dev = *(void***)0x0B5CB814u;
    if (n && dev && !g_natActive) {              /* IDirect3DDevice8::Clear(target) on the bands (the native renderer draws its own) */
        void** vt = *(void***)dev;
        ((long (__stdcall*)(void*, DWORD, const BandRect*, DWORD, DWORD, float, DWORD))vt[36])
            (dev, (DWORD)n, g_bands, 1 /* D3DCLEAR_TARGET */, 0xFF000000, 1.0f, 0);
    }
    QueryPerformanceCounter(&tExit0);
}

/*
 * Audio streaming (music/voice dropouts, e.g. on "get out my way").
 * The emulator plays 16-bit stereo 20833 Hz through a 16 KB DirectSound buffer
 * in two 8 KB halves: only when DirectSound signals that a half has finished
 * (poll 0x4017D0, called at 0x40827A) does it run the sound CPU fiber and copy
 * the next half (0x401830, called at 0x4082D1). If the emulator stalls just
 * then (texture uploads when a race starts, ~115 ms), only one half (98 ms) is
 * queued and the sound breaks up, always at the same moment of the music.
 * Now: a 64 KB buffer, filled continuously in small pieces so that ~180 ms is
 * always queued ahead of the play cursor (latency ~35 ms above the original average),
 * with silence written just past the end so a longer stall gives a short
 * gap instead of repeating old sound. The sound emulation itself is unchanged.
 */
#define AUDIO_POLL_CALL 0x0040827Au
#define AUDIO_POLL_FUNC 0x004017D0u
#define AUDIO_OUT_CALL  0x004082D1u
#define AUDIO_OUT_FUNC  0x00401830u
#define AUDIO_SIZE_IMM  0x004025F4u      /* mov [0xB5CB80C], 0x4000 : imm32 */
#define AUD_BUF   0x10000u               /* bytes in the DirectSound buffer */
#define AUD_RATE  (20833u * 4u)          /* bytes per second */
#define AUD_TARGET (AUD_RATE * 180u / 1000u & ~3u)   /* ~150 ms usable: DirectSound already holds ~30 ms */
#define AUD_MAX    (AUD_RATE * 350u / 1000u & ~3u)
#define AUD_REQ    1024u                 /* request size in 16-bit samples (~25 ms) */
#define AUD_DSB    (*(void***)0x0B5CA7C8u)
#define AUD_OK     (*(volatile DWORD*)0x0B5CB7FCu)
#define AUD_NEEDED (*(volatile DWORD*)0x065781B0u)

static int g_audStream;                  /* continuous streaming installed */
static DWORD g_audPos, g_audInit, g_audUnderruns;
static HANDLE g_audRaw, g_audTxt;
static LARGE_INTEGER g_audFreq, g_audT0;

static int AudCursors(DWORD* play, DWORD* wcur) {
    void** b = AUD_DSB;
    if (!AUD_OK || !b) return 0;
    return ((long (__stdcall*)(void*, DWORD*, DWORD*))(*(void***)b)[4])(b, play, wcur) == 0;
}

/* bytes queued ahead of the play cursor. Counted as totals (written - played)
   rather than from the ring positions, so a stall long enough for the play
   cursor to overtake us is seen as an underrun, not as a full buffer. */
static DWORD g_audLastPlay;
static LONGLONG g_audWritten, g_audPlayed;
static DWORD AudQueued(void) {
    DWORD play, wcur;
    if (!AudCursors(&play, &wcur)) return AUD_TARGET;
    DWORD safe = (wcur - play) % AUD_BUF;
    if (!g_audInit) {
        g_audPos = wcur & ~3u; g_audLastPlay = play;
        g_audPlayed = 0; g_audWritten = safe; g_audInit = 1;
    }
    g_audPlayed += (play - g_audLastPlay) % AUD_BUF;
    g_audLastPlay = play;
    LONGLONG q = g_audWritten - g_audPlayed;
    if (q < (LONGLONG)safe) {                      /* the play cursor overtook us */
        g_audPos = wcur & ~3u; g_audWritten = g_audPlayed + safe; q = safe; g_audUnderruns++;
    }
    return (DWORD)q;
}

static int __cdecl AudioPoll(void) {
    if (!AUD_OK || !AUD_DSB) return 0;
    if (g_sxFast & 1) { AudQueued(); return (int)AUD_REQ; }    /* extraction: produce without waiting for playback */
    return AudQueued() < AUD_TARGET ? (int)AUD_REQ : 0;
}

static void AudLog(const char* tag, DWORD bytes, DWORD q) {
    if (!g_audTxt) return;
    DWORD play = 0, wcur = 0, n; AudCursors(&play, &wcur);
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    char line[160];
    wsprintfA(line, "%lu ms %s bytes=%lu queued=%lu play=%lu pos=%lu underruns=%lu\r\n",
              (unsigned long)((t.QuadPart - g_audT0.QuadPart) * 1000 / g_audFreq.QuadPart), tag, bytes, q, play,
              g_audPos, g_audUnderruns);
    WriteFile(g_audTxt, line, lstrlenA(line), &n, NULL);
}

static void AudStreamWrite(const unsigned char* src) {
    void** b = AUD_DSB;
    if (!AUD_OK || !b) return;
    DWORD q = AudQueued();
    DWORD bytes = AUD_NEEDED * 2u & ~3u;
    SxCapture(src, bytes);
    if (g_sxAuto) return;                          /* extracting: nothing to hear */
    if (q + bytes > AUD_MAX) bytes = q < AUD_MAX ? (AUD_MAX - q) & ~3u : 0;   /* too far ahead: drop the rest */
    DWORD lockLen = bytes + 4096u;                                            /* + silence after it */
    void *p1, *p2; DWORD l1, l2;
    if (((long (__stdcall*)(void*, DWORD, DWORD, void**, DWORD*, void**, DWORD*, DWORD))(*(void***)b)[11])
            (b, g_audPos, lockLen, &p1, &l1, &p2, &l2, 0)) return;
    DWORD done = 0;
    unsigned char* dst[2] = { p1, p2 }; DWORD len[2] = { l1, l2 };
    for (int i = 0; i < 2; i++) {
        if (!dst[i]) continue;
        DWORD c = len[i], d = bytes > done ? bytes - done : 0;
        if (d > c) d = c;
        if (d) memcpy(dst[i], src + done, d);
        if (c > d) memset(dst[i] + d, 0, c - d);
        done += c;
    }
    ((long (__stdcall*)(void*, void*, DWORD, void*, DWORD))(*(void***)b)[19])(b, p1, l1, p2, l2);
    if (g_audRaw) { DWORD n; WriteFile(g_audRaw, src, bytes, &n, NULL); }
    g_musGameAudioTick = GetTickCount();
    g_audPos = (g_audPos + bytes) % AUD_BUF;
    g_audWritten += bytes;
    AudLog("write", bytes, q);
}

static void __cdecl AudioOutWrapper(void* src) {
    if (g_audStream) { AudStreamWrite((const unsigned char*)src); return; }
    if (g_audRaw) {                                /* original path, dump only */
        DWORD size = *(volatile DWORD*)0x0B5CB80Cu / 2, n;
        AudLog("half", size, 0);
        if (size && size <= 0x10000) WriteFile(g_audRaw, src, size, &n, NULL);
    }
    ((void (__cdecl*)(void*))AUDIO_OUT_FUNC)(src);
}

static int PatchCall(DWORD at, DWORD oldTarget, void* newTarget) {
    unsigned char* c = (unsigned char*)at;
    if (c[0] != 0xE8 || (DWORD)(at + 5 + *(int*)(c + 1)) != oldTarget) return 0;
    DWORD old;
    VirtualProtect(c, 5, PAGE_EXECUTE_READWRITE, &old);
    *(int*)(c + 1) = (int)((unsigned char*)newTarget - (c + 5));
    VirtualProtect(c, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), c, 5);
    return 1;
}

/* Sound commands: the 68020 writes a word to 0x510041; the emulator queues
   0x402A10(word), which stores it at 0x495000 (latch read by the sound CPU)
   and switches to the sound CPU fiber. The push of 0x402A10 is at 0x411A89. */
#define SOUNDCMD_PUSH 0x00411A89u
#define SOUNDCMD_FUNC 0x00402A10u
/* ---- sound extraction.
   The game's own sound commands are blocked; each id is played alone on
   channel 0 ("C0 20 id FF E8 80 7C 7F") and what the sound CPU produces is
   saved as <dir>\snd_XX.wav until 1.5 s of silence.
   - from the launcher ("Estrai musica"): all 256 ids into <game>\musica, fast
     (the sound CPU produces audio without waiting for playback and the emulator
     runs without frame limit; the result is the same audio), muted; then the
     whole soundtracks are built (SxBuildSongs) and the game closes;
   - test mode: RB_SNDEXTRACT=<dir>, RB_SNDIDS=<hex ids>, RB_SNDMAXSEC, RB_SNDFAST. */
static int g_sxOn, g_sxIdx, g_sxN, g_sxPhase;
static DWORD g_sxMaxSec = 240;
static unsigned char g_sxPar[5] = { 0xFF, 0xE8, 0x80, 0x7C, 0x7F };
static DWORD g_sxFrames, g_sxLen, g_sxCap, g_sxLoud;
static unsigned char g_sxIds[256], *g_sxBuf;
static char g_sxDir[MAX_PATH];
static int g_sxKept;                      /* pieces kept in 'musica' (g_sxAuto: started from the launcher) */

static void SxSend(unsigned b) { ((void (__cdecl*)(unsigned))SOUNDCMD_FUNC)(b); }

static void SxCapture(const unsigned char* src, DWORD bytes) {
    if (!g_sxOn || g_sxPhase != 2 || !bytes) return;
    if (g_sxLen + bytes > g_sxCap) {
        DWORD cap = (g_sxLen + bytes) * 2 + (1u << 20);
        unsigned char* nb = (unsigned char*)HeapReAlloc(GetProcessHeap(), 0, g_sxBuf, cap);
        if (!nb) return;
        g_sxBuf = nb; g_sxCap = cap;
    }
    memcpy(g_sxBuf + g_sxLen, src, bytes);
    const short* smp = (const short*)src;
    for (DWORD i = 0; i < bytes / 2; i++)
        if (smp[i] > 96 || smp[i] < -96) g_sxLoud = g_sxLen + (i + 1) * 2;
    g_sxLen += bytes;
}

static void SxSaveWav(unsigned id) {
    char path[MAX_PATH]; DWORD n;
    DWORD len = g_sxLoud + 4 * 2083;                 /* keep a 0.1 s tail */
    if (len > g_sxLen) len = g_sxLen;
    len &= ~3u;
    /* a looping sound never goes silent: still loud near the length limit */
    int looped = g_sxLoud + 6u * 20833u >= g_sxMaxSec * 20833u * 4u;
    DWORD ms = (DWORD)(len / 4 * 1000ull / 20833);
    int keep = !g_sxAuto || (ms >= 250 && !looped); /* the 'musica' folder: pieces that end by themselves */
    if (keep && g_sxAuto) g_sxKept++;
    wsprintfA(path, "%s\\snd_%02X.wav", g_sxDir, id);
    HANDLE f = keep ? CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL) : INVALID_HANDLE_VALUE;
    if (f != INVALID_HANDLE_VALUE) {
        struct { char riff[4]; DWORD size; char wave[8]; DWORD fmtLen; WORD fmt, ch; DWORD rate, bps; WORD align, bits;
                 char data[4]; DWORD dlen; } h = { {'R','I','F','F'}, 36 + len, {'W','A','V','E','f','m','t',' '}, 16, 1, 2,
                 20833, 20833 * 4, 4, 16, {'d','a','t','a'}, len };
        WriteFile(f, &h, sizeof h, &n, NULL);
        WriteFile(f, g_sxBuf, len, &n, NULL);
        CloseHandle(f);
    }
    wsprintfA(path, !g_sxAuto ? "%s\\index.txt" : g_lang ? "%s\\extraction.txt" : "%s\\estrazione.txt", g_sxDir);
    f = CreateFileA(path, FILE_APPEND_DATA, 0, NULL, OPEN_ALWAYS, 0, NULL);
    if (f != INVALID_HANDLE_VALUE) {
        char line[96];
        wsprintfA(line, "%02X %lu ms%s\r\n", id, (unsigned long)ms, looped ? " (max length reached)" : "");
        WriteFile(f, line, lstrlenA(line), &n, NULL); CloseHandle(f);
    }
}

static void SxFinish(void);
static void InstallSoundCmdHook(void);
static void SxTick(void) {                           /* once per emulated frame */
    if (!g_sxOn) return;
    if (g_sxFast & 2) *(volatile int*)0x0B5CA570u = 1;    /* emulator: no frame limit */
    g_sxFrames++;
    switch (g_sxPhase) {
    case 0: if (g_sxFrames > 600) g_sxPhase = 1; break;      /* let the sound CPU boot */
    case 1:
        if (g_sxIdx >= g_sxN) { g_sxPhase = 4; break; }
        SxSend(0xC0); SxSend(0x20); SxSend(g_sxIds[g_sxIdx]);
        for (int i = 0; i < 5; i++) SxSend(g_sxPar[i]);
        g_sxLen = 0; g_sxLoud = 0; g_sxFrames = 0; g_sxPhase = 2; break;
    case 2: {
        int silent = g_sxFrames > 60 && g_sxLen > g_sxLoud + 6u * 20833u;   /* 1.5 s of silence */
        if (silent || g_sxLen >= g_sxMaxSec * 20833u * 4u) {
            SxSaveWav(g_sxIds[g_sxIdx]); SxSend(0xC0);
            g_sxFrames = 0; g_sxPhase = 3;
        }
        break; }
    case 3: if (g_sxFrames > 30) { g_sxIdx++; g_sxPhase = 1; } break;
    case 4: if (g_sxAuto == 1) { g_sxAuto = 2; SxFinish(); } break;
    }
    static DWORD lastTitle;
    if (g_sxAuto == 1 && g_gameWnd && GetTickCount() - lastTitle > 250) {
        wchar_t t[128];
        wsprintfW(t, TR(L"Radikal Bikers – Estrazione musica: %d / %d", L"Radikal Bikers – Extracting music: %d / %d"),
                  g_sxIdx, g_sxN);
        SetWindowTextW(g_gameWnd, t);
        lastTitle = GetTickCount();
    }
}

static void SxInit(void) {
    char ids[1024];
    if (!GetEnvironmentVariableA("RB_SNDEXTRACT", g_sxDir, sizeof g_sxDir)) return;
    if (!GetEnvironmentVariableA("RB_SNDIDS", ids, sizeof ids)) return;
    char mx[16];
    if (GetEnvironmentVariableA("RB_SNDMAXSEC", mx, sizeof mx) && atoi(mx) > 0) g_sxMaxSec = atoi(mx);
    if (GetEnvironmentVariableA("RB_SNDFAST", mx, sizeof mx)) g_sxFast = atoi(mx);   /* 1 audio, 2 frames, 3 both */
    char par[64];
    if (GetEnvironmentVariableA("RB_SNDPARAMS", par, sizeof par)) {          /* 5 hex bytes */
        char* q = par;
        for (int i = 0; i < 5 && *q; i++) { g_sxPar[i] = (unsigned char)strtoul(q, &q, 16); }
    }
    for (char* p = ids; *p && g_sxN < 256; ) {
        while (*p == ' ' || *p == ',') p++;
        if (!*p) break;
        unsigned v = 0; int digits = 0;
        while ((*p >= '0' && *p <= '9') || (*p >= 'A' && *p <= 'F') || (*p >= 'a' && *p <= 'f')) {
            v = v * 16 + (*p <= '9' ? *p - '0' : (*p | 32) - 'a' + 10); p++; digits++;
        }
        if (!digits) { p++; continue; }
        g_sxIds[g_sxN++] = (unsigned char)v;
    }
    g_sxBuf = (unsigned char*)HeapAlloc(GetProcessHeap(), 0, 1u << 20); g_sxCap = 1u << 20;
    g_sxOn = g_sxN > 0 && g_sxBuf;
}

/* ---- whole soundtracks (same as tools/makebrani.py): the pieces in the order
   the game's sound scripts (68020 ROM tables) play them, joined with the
   waveform jump taken out over 6 ms, resampled to 48 kHz (windowed sinc) */
/* "I'm the Pizza Man": the Margherita and Diavola races (the name stays "gara_diavola") */
static const unsigned char kSgDiavola[] = { 0x39, 0x32, 0x33, 0x32, 0x34, 0x35, 0x36, 0x37, 0x38, 0x37, 0x38, 0x3C, 0x3D,
    0x3F, 0x44, 0x43, 0x44, 0x45, 0x42, 0x51, 0x52, 0x51, 0x53, 0x3E, 0x3D, 0x40, 0x48, 0x46, 0x49, 0x3A, 0x54, 0x3B,
    0x47, 0x55, 0x52, 0x51, 0x53, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F, 0x50, 0x48, 0x46, 0x49, 0x3A, 0x41 };
static const unsigned char kSgCapricciosa[] = { 0xB2,                  /* the Capricciosa race */ 0xB3, 0xB4, 0xAA, 0xAB, 0xAC, 0xAD, 0xAE, 0xAF, 0xB0, 0xB1, 0xB2, 0xB6,
    0xB6, 0xB7, 0xB8, 0xAC, 0xAD, 0xAE, 0xAF, 0xB3, 0xB4, 0xB5, 0xB6, 0xB6, 0xB6, 0xB7, 0xB8 };
static const unsigned char kSgMenu[] = { 0x39, 0x32, 0x33, 0x32, 0x34 };
static const unsigned char kSgSelezione[] = { 0x39, 0x35, 0x36, 0x37, 0x38 };
static const unsigned char kSgTitoli[] = { 0xBE, 0xB9, 0xBB, 0xB9, 0xBB, 0xB9, 0xBA, 0xBE, 0xBD, 0xBD, 0xBD, 0xBC, 0xBF };
static const unsigned char kSgFinale[] = { 0x32, 0x33, 0x33, 0x32, 0x33, 0x34, 0x35, 0x36, 0x56, 0x45, 0x42, 0x51, 0x52, 0x53, 0x41 };
static const unsigned char kSgBreve[] = { 0xB2, 0xB7, 0xB6, 0xB2, 0xB3, 0xB4, 0xB5 };
/* same order as kSongIt / kSongEn (music.c): the file names follow the launcher language */
static const struct { const unsigned char* ids; int n, loop; } kSongs[] = {
    { kSgDiavola, sizeof kSgDiavola, 0 }, { kSgCapricciosa, sizeof kSgCapricciosa, 0 },
    { kSgMenu, sizeof kSgMenu, 1 }, { kSgSelezione, sizeof kSgSelezione, 1 },
    { kSgTitoli, sizeof kSgTitoli, -1 }, { kSgFinale, sizeof kSgFinale, -1 },
    { kSgBreve, sizeof kSgBreve, -1 } };
#define SONG_FILE(si) (g_lang ? "track_" : "brano_"), (g_lang ? kSongEn[si] : kSongIt[si])

static void SxWavHeader(HANDLE f, DWORD rate, DWORD bytes) {
    struct { char riff[4]; DWORD size; char wave[8]; DWORD fmtLen; WORD fmt, ch; DWORD rate, bps; WORD align, bits;
             char data[4]; DWORD dlen; } h = { {'R','I','F','F'}, 36 + bytes, {'W','A','V','E','f','m','t',' '}, 16, 1, 2,
             rate, rate * 4, 4, 16, {'d','a','t','a'}, bytes };
    DWORD n; WriteFile(f, &h, sizeof h, &n, NULL);
}

/* one extracted piece (20833 Hz stereo), without the silence around it */
static short* SxLoadPiece(int id, DWORD* frames) {
    char path[MAX_PATH]; DWORD n;
    *frames = 0;
    wsprintfA(path, "%s\\snd_%02X.wav", g_sxDir, id);
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return NULL;
    DWORD size = GetFileSize(f, NULL);
    short* d = size > 44 ? (short*)HeapAlloc(GetProcessHeap(), 0, size) : NULL;
    if (!d || !ReadFile(f, d, size, &n, NULL) || n != size) { CloseHandle(f); if (d) HeapFree(GetProcessHeap(), 0, d); return NULL; }
    CloseHandle(f);
    short* s = d + 22; DWORD fr = (size - 44) / 4, a = 0, b = fr;
    while (a < b && !s[a * 2] && !s[a * 2 + 1]) a++;
    while (b > a && !s[b * 2 - 2] && !s[b * 2 - 1]) b--;
    memmove(d, s + a * 2, (b - a) * 4);
    *frames = b - a;
    return d;
}

#define SX_TAPS 32
#define SX_PH 512
static void SxBuildSongs(void) {
    static float kern[SX_PH + 1][SX_TAPS];
    for (int p = 0; p <= SX_PH; p++) {                      /* sinc x Blackman, one row per fractional phase */
        float sum = 0;
        for (int k = 0; k < SX_TAPS; k++) {
            double u = (k - (SX_TAPS / 2 - 1)) - (double)p / SX_PH;
            double sn = u == 0 ? 1 : sin(3.14159265358979 * u) / (3.14159265358979 * u);
            double w = 0.42 + 0.5 * cos(3.14159265358979 * u / (SX_TAPS / 2)) + 0.08 * cos(2 * 3.14159265358979 * u / (SX_TAPS / 2));
            kern[p][k] = (float)(sn * (fabs(u) < SX_TAPS / 2 ? w : 0)); sum += kern[p][k];
        }
        for (int k = 0; k < SX_TAPS; k++) kern[p][k] /= sum;
    }
    char path[MAX_PATH]; DWORD n;
    wsprintfA(path, "%s\\%s", g_sxDir, g_lang ? "tracks.txt" : "brani.txt");
    HANDLE idx = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    const char* head = "# file  pezzo  inizio  durata   (frame a 48000 Hz) - generato dal DSOUND.dll\r\n"
                       "# file  piece  start   length   (48000 Hz frames) - made by DSOUND.dll; 'loop <file> <n>' = loop point\r\n";
    if (idx != INVALID_HANDLE_VALUE) WriteFile(idx, head, lstrlenA(head), &n, NULL);
    for (unsigned si = 0; si < sizeof kSongs / sizeof kSongs[0]; si++) {
        short* pc[64]; DWORD pf[64], total = 0; int ok = 1;
        for (int k = 0; k < kSongs[si].n; k++) { pc[k] = SxLoadPiece(kSongs[si].ids[k], &pf[k]); total += pf[k]; ok &= pc[k] != NULL; }
        short* in = ok && total ? (short*)HeapAlloc(GetProcessHeap(), 0, total * 4) : NULL;
        DWORD start[65], pos = 0;
        if (in) for (int k = 0; k < kSongs[si].n; k++) {
            start[k] = pos;
            memcpy(in + pos * 2, pc[k], pf[k] * 4);
            if (k && pf[k]) {                               /* take the waveform jump at the join out over 6 ms */
                const int SM = 20833 * 6 / 1000;
                for (int c = 0; c < 2; c++) {
                    int step = in[(pos - 1) * 2 + c] - in[pos * 2 + c];
                    for (int i = 0; i < SM && i < (int)pf[k]; i++) {
                        int v = in[(pos + i) * 2 + c] + step * (SM - i) / SM;
                        in[(pos + i) * 2 + c] = (short)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
                    }
                }
            }
            pos += pf[k];
        }
        for (int k = 0; k < kSongs[si].n; k++) if (pc[k]) HeapFree(GetProcessHeap(), 0, pc[k]);
        if (!in) continue;
        start[kSongs[si].n] = total;
        DWORD outN = (DWORD)((unsigned long long)total * 48000 / 20833);
        wsprintfA(path, "%s\\%s%s.wav", g_sxDir, SONG_FILE(si));
        HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
        if (f != INVALID_HANDLE_VALUE) {
            SxWavHeader(f, 48000, outN * 4);
            static short blk[8192 * 2];
            for (DWORD j0 = 0; j0 < outN; j0 += 8192) {
                DWORD m = outN - j0 < 8192 ? outN - j0 : 8192;
                for (DWORD j = 0; j < m; j++) {
                    double t = (double)(j0 + j) * 20833.0 / 48000.0;
                    long i0 = (long)t; int ph = (int)((t - i0) * SX_PH + 0.5);
                    float l = 0, r = 0;
                    for (int k = 0; k < SX_TAPS; k++) {
                        long i = i0 + k - (SX_TAPS / 2 - 1);
                        if (i < 0 || i >= (long)total) continue;
                        l += kern[ph][k] * in[i * 2]; r += kern[ph][k] * in[i * 2 + 1];
                    }
                    blk[j * 2] = (short)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
                    blk[j * 2 + 1] = (short)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
                }
                WriteFile(f, blk, m * 4, &n, NULL);
            }
            CloseHandle(f);
        }
        HeapFree(GetProcessHeap(), 0, in);
        if (idx == INVALID_HANDLE_VALUE) continue;
        for (int k = 0; k < kSongs[si].n; k++) {
            DWORD a = (DWORD)(((unsigned long long)start[k] * 48000 + 10416) / 20833);
            DWORD b = k + 1 < kSongs[si].n ? (DWORD)(((unsigned long long)start[k + 1] * 48000 + 10416) / 20833) : outN;
            char line[96]; wsprintfA(line, "%s%s.wav %02X %lu %lu\r\n", SONG_FILE(si), kSongs[si].ids[k],
                                     (unsigned long)a, (unsigned long)(b - a));
            WriteFile(idx, line, lstrlenA(line), &n, NULL);
        }
        if (kSongs[si].loop >= 0) {
            char line[96]; wsprintfA(line, "loop %s%s.wav %d\r\n", SONG_FILE(si), kSongs[si].loop);
            WriteFile(idx, line, lstrlenA(line), &n, NULL);
        }
    }
    if (idx != INVALID_HANDLE_VALUE) CloseHandle(idx);
}

static void SxWriteReadme(void) {
    char path[MAX_PATH]; DWORD n;
    wsprintfA(path, "%s\\LEGGIMI - README.txt", g_sxDir);
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    static const char it[] =
        "Musica di Radikal Bikers riprodotta dal DSOUND.dll invece che dal processore sonoro emulato.\r\n"
        "Estratta dal gioco con il pulsante \"Estrai musica\" del launcher.\r\n\r\n"
        "snd_XX.wav = frammento numero XX (esadecimale). La musica del gioco e' una catena di frammenti\r\n"
        "sul canale 0: il DLL li attacca senza giunture, indipendentemente dagli scatti del gioco.\r\n"
        "brano_*.wav + brani.txt = colonne sonore intere, nell'ordine in cui il gioco suona i frammenti.\r\n\r\n"
        "Per sostituire un brano con una registrazione migliore (WAV o FLAC) mettila nella cartella\r\n"
        "sostituzioni con il nome del brano: gara_diavola (gare di Margherita e Diavola),\r\n"
        "gara_capricciosa, menu, selezione, titoli, finale, breve. Viene allineata da sola all'avvio;\r\n"
        "l'esito e' in sostituzioni\\risultato.txt. Vanno bene anche i nomi inglesi.\r\n\r\n"
        "Per tornare alla musica originale: radikalb_fix.ini, sezione [Audio], ExternalMusic=0\r\n"
        "(oppure rinominare questa cartella). estrazione.txt = elenco di tutti i suoni estratti.\r\n";
    static const char en[] =
        "Radikal Bikers music played by DSOUND.dll instead of the emulated sound CPU.\r\n"
        "Extracted from the game with the launcher's \"Extract music\" button.\r\n\r\n"
        "snd_XX.wav = piece number XX (hexadecimal). The game's music is a chain of pieces on\r\n"
        "channel 0: the DLL joins them seamlessly, regardless of the game's hitches.\r\n"
        "track_*.wav + tracks.txt = whole soundtracks, in the order the game plays the pieces.\r\n\r\n"
        "To replace a soundtrack with a better recording (WAV or FLAC) put it in the replacements\r\n"
        "folder named after the soundtrack: race_diavola (Margherita and Diavola races),\r\n"
        "race_capricciosa, menu, selection, titles, ending, short. It is aligned automatically at\r\n"
        "start-up; the result is in replacements\\result.txt. The Italian names work too.\r\n\r\n"
        "To go back to the original music: radikalb_fix.ini, section [Audio], ExternalMusic=0\r\n"
        "(or rename this folder). extraction.txt = list of every extracted sound.\r\n";
    static const char sep[] = "\r\n----------------------------------------------------------------------\r\n\r\n";
    WriteFile(f, g_lang ? en : it, (g_lang ? sizeof en : sizeof it) - 1, &n, NULL);
    WriteFile(f, sep, sizeof sep - 1, &n, NULL);
    WriteFile(f, g_lang ? it : en, (g_lang ? sizeof it : sizeof en) - 1, &n, NULL);
    CloseHandle(f);
}

static void SxFinish(void) {
    if (g_gameWnd) SetWindowTextW(g_gameWnd, TR(L"Radikal Bikers – Creazione dei brani interi...",
                                                L"Radikal Bikers – Building the whole soundtracks..."));
    SxBuildSongs();
    SxWriteReadme();
    wchar_t m[400];
    wsprintfW(m, TR(L"Estrazione completata: %d frammenti musicali e 7 brani interi nella cartella \"musica\".\n\n"
                    L"Il gioco ora si chiude: riavvialo per giocare con la musica esterna.",
                    L"Extraction complete: %d music pieces and 7 whole soundtracks in the \"music\" folder.\n\n"
                    L"The game will now close: start it again to play with the external music."), g_sxKept);
    MessageBoxW(g_gameWnd, m, L"Radikal Bikers", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
    TerminateProcess(GetCurrentProcess(), 0);      /* at once: the emulator does not need to shut down */
}

/* from the launcher: extract everything into <game>\musica (an existing folder is
   kept as "musica (vecchia N)") */
static int SxStartAuto(void) {
    char dir[MAX_PATH], base[MAX_PATH], old[MAX_PATH + 32], keep[MAX_PATH + 32], *p;
    GetModuleFileNameA(NULL, base, MAX_PATH);
    p = strrchr(base, '\\'); if (p) p[1] = 0; else base[0] = 0;
    wsprintfA(dir, "%s%s", base, g_lang ? "music" : "musica");
    keep[0] = 0;
    for (int l = 0; l < 2; l++) {                    /* an existing music folder, in either language */
        char cur[MAX_PATH];
        wsprintfA(cur, "%s%s", base, l ? "music" : "musica");
        if (GetFileAttributesA(cur) == INVALID_FILE_ATTRIBUTES) continue;
        for (int i = 1; i < 100; i++) {
            wsprintfA(old, g_lang ? "%s (old %d)" : "%s (vecchia %d)", cur, i);
            if (GetFileAttributesA(old) == INVALID_FILE_ATTRIBUTES) { if (MoveFileA(cur, old) && !keep[0]) lstrcpyA(keep, old); break; }
        }
    }
    CreateDirectoryA(dir, NULL);
    if (keep[0]) {                                  /* the user's better recordings come along (named in the current language) */
        static const char* const kRep[2] = { "sostituzioni", "replacements" };
        for (int d = 0; d < 2; d++) {
            char from[MAX_PATH + 48], to[MAX_PATH + 16];
            wsprintfA(from, "%s\\%s", keep, kRep[d]); wsprintfA(to, "%s\\%s", dir, kRep[g_lang ? 1 : 0]);
            if (MoveFileA(from, to)) break;
        }
    }
    if (GetFileAttributesA(dir) == INVALID_FILE_ATTRIBUTES || !g_audStream) return 0;
    lstrcpynA(g_sxDir, dir, sizeof g_sxDir);
    for (int i = 0; i < 256; i++) g_sxIds[i] = (unsigned char)i;
    g_sxN = 256; g_sxMaxSec = 30; g_sxFast = 3; g_sxIdx = 0; g_sxPhase = 0; g_sxFrames = 0; g_sxKept = 0;
    if (!g_sxBuf) { g_sxBuf = (unsigned char*)HeapAlloc(GetProcessHeap(), 0, 1u << 20); g_sxCap = 1u << 20; }
    if (!g_sxBuf) return 0;
    g_sxAuto = 1; g_sxOn = 1;
    InstallSoundCmdHook();
    return 1;
}

static void __cdecl SoundCmd(unsigned data) {
    if (g_audTxt) {
        /* audio position (in stereo frames) where the sound CPU will see this command:
           everything written + what it has produced but not yet handed over */
        LONGLONG pos = g_audWritten / 4 + *(volatile DWORD*)0x065781C0u / 2;
        AudLog("cmd", data & 0xFFFF, (DWORD)pos);
    }
    if (g_sxOn) return;                              /* extraction: the game stays silent */
    MusFeed(data, SxSend);                           /* music pieces go to the external player */
}

static void InstallSoundCmdHook(void) {
    unsigned char* p = (unsigned char*)SOUNDCMD_PUSH;
    if (p[0] != 0x68 || *(DWORD*)(p + 1) != SOUNDCMD_FUNC) return;
    DWORD old;
    VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old);
    *(DWORD*)(p + 1) = (DWORD)SoundCmd;
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
}

/* sound CPU audio position in 20833 Hz frames: handed to DirectSound + produced, not yet handed */
static LONGLONG AudGamePos(void) { return g_audWritten / 4 + *(volatile DWORD*)0x065781C0u / 2; }

static void InstallAudio(void) {
    char base[MAX_PATH], path[MAX_PATH], ini[MAX_PATH], *p;
    GetModuleFileNameA(NULL, ini, MAX_PATH);
    p = strrchr(ini, '\\'); strcpy(p ? p + 1 : ini, "radikalb_fix.ini");
    /* RB_AUDIODUMP=<base> or [Debug] AudioLog=1 in the ini (to send a report):
       recording of the game's sound commands and audio, radikalb_audio.txt / .raw */
    int dump = GetEnvironmentVariableA("RB_AUDIODUMP", base, sizeof base) != 0;
    if (!dump && GetPrivateProfileIntA("Debug", "AudioLog", 0, ini)) {
        lstrcpyA(base, ini); p = strrchr(base, '\\'); strcpy(p ? p + 1 : base, "radikalb_audio"); dump = 1;
    }
    if (dump) {
        wsprintfA(path, "%s.raw", base);
        g_audRaw = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
        wsprintfA(path, "%s.txt", base);
        g_audTxt = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
        if (g_audRaw == INVALID_HANDLE_VALUE) g_audRaw = NULL;
        if (g_audTxt == INVALID_HANDLE_VALUE) g_audTxt = NULL;
        QueryPerformanceFrequency(&g_audFreq); QueryPerformanceCounter(&g_audT0);
    }
    GetModuleFileNameA(NULL, ini, MAX_PATH);
    p = strrchr(ini, '\\'); strcpy(p ? p + 1 : ini, "radikalb_fix.ini");
    SxInit();
    MusInit(ini);                                    /* [Audio] ExternalMusic=0 turns it off */
    InstallSoundCmdHook();                           /* also repairs the game's broken sound commands (music.c) */
    /* [Audio] Stream=0 in radikalb_fix.ini restores the original behaviour */
    int stream = GetPrivateProfileIntA("Audio", "Stream", 1, ini);
    unsigned* imm = (unsigned*)AUDIO_SIZE_IMM;
    if (stream && *imm == 0x4000 && ((unsigned char*)AUDIO_SIZE_IMM)[-6] == 0xC7) {
        DWORD old;
        VirtualProtect(imm, 4, PAGE_EXECUTE_READWRITE, &old);
        *imm = AUD_BUF;
        VirtualProtect(imm, 4, old, &old);
        if (PatchCall(AUDIO_POLL_CALL, AUDIO_POLL_FUNC, (void*)AudioPoll)) g_audStream = 1;
        else *imm = 0x4000;
    }
    if (g_audStream || g_audRaw) PatchCall(AUDIO_OUT_CALL, AUDIO_OUT_FUNC, (void*)AudioOutWrapper);
    if (g_audStream) g_musGamePos = AudGamePos;      /* positions are only counted when streaming */
}

static void InstallSkyExtend(void) {
    unsigned char* c = (unsigned char*)RENDER_CALL;
    if (c[0] != 0xE8 || (DWORD)(RENDER_CALL + 5 + *(int*)(c + 1)) != RENDER_FUNC) return;
    DWORD old;
    VirtualProtect(c, 5, PAGE_EXECUTE_READWRITE, &old);
    *(int*)(c + 1) = (int)((unsigned char*)RenderWrapper - (c + 5));
    VirtualProtect(c, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), c, 5);
}

static void WINAPI NoDebugBreak(void) { }

static void InstallDebugBreakFix(void) {
    void** slot = (void**)DEBUGBREAK_IAT_SLOT;
    FARPROC k32 = GetProcAddress(GetModuleHandleA("kernel32.dll"), "DebugBreak");
    HMODULE kb = GetModuleHandleA("kernelbase.dll");
    FARPROC kbase = kb ? GetProcAddress(kb, "DebugBreak") : NULL;
    if (*slot != (void*)k32 && (!kbase || *slot != (void*)kbase)) return;   /* not what we expect */
    DWORD old;
    VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old);
    *slot = (void*)NoDebugBreak;
    VirtualProtect(slot, sizeof(void*), old, &old);
}

/*
 * NPC preview (area zones). Besides timed zones, the game has a table of map
 * rectangles ([$FE4E62], [$FE4E66] entries of 16 bytes: x min, x max, z min,
 * z max, ..., spawn list at +8). When the bike (object 0 of the table at
 * $FE0880) enters a rectangle the zone's NPCs/props are created -- typically
 * right after a corner, so they pop in -- and destroyed when it leaves. Zone
 * numbers continue after the timed zones (object $50).
 * We widen every rectangle by NPC_AREA_MARGIN (once per circuit; that table is
 * only used for spawning; areas that also create invisible logic objects are
 * left alone) so they are created while the bike approaches, and hold each
 * such object still until the bike is within NPC_RELEASE_DIST of it, so its
 * action (e.g. two men pushing bins) starts in front of the player.
 * Holding = not running its behaviour at all: the per-object behaviour call in
 * the 68020 dispatcher (0xDCB2 / 0xDD18, "jsr (a2)") is redirected to a small
 * routine in unused ROM (NPC_CAVE) that skips the call when the object's slot
 * is marked in a byte table (NPC_HOLD, one byte per slot) kept by the DLL.
 * (Timed zones are NOT touched: the game also uses their triggers to place the
 * bike along the track, e.g. after a shortcut.)
 */
#define M68K(a)        ((unsigned char*)(M68K_MEM + ((a) & 0xFFFFFF)))
#define OBJ_TABLE      0xFE0880u
#define OBJ_COUNT      0x72
#define NPC_AREA_MARGIN  2000
#define NPC_RELEASE_DIST 700
static unsigned R16(unsigned a) { unsigned char* p = M68K(a); return (p[0] << 8) | p[1]; }
static unsigned R32(unsigned a) { return (R16(a) << 16) | R16(a + 2); }
static void W16(unsigned a, unsigned v) { unsigned char* p = M68K(a); p[0] = (unsigned char)(v >> 8); p[1] = (unsigned char)v; }

static struct { unsigned tab, cnt; short orig[128][4]; } g_areaTabs[8];  /* per circuit */
#define NPC_CAVE   0x32200u          /* 68020 address, unused (0xFF) ROM space */
#define NPC_HOLD   0x32400u          /* one byte per object slot: nonzero = hold */
static unsigned g_holdId[OBJ_COUNT];  /* object (zone, entry) being held, 0 = none */
static unsigned g_seenId[OBJ_COUNT];  /* object last seen in the slot */

/*
 * Pedestrians also hide themselves by distance: their behaviours (0x11924,
 * 0x11C10, 0x11CFE) call 0x12150, which says "near" only within 10 track
 * segments ahead (d = obj $76 - player $FE6A5C) or 1 behind. Not near: they
 * set bit 15 of their type word (the emitter skips such objects) and idle;
 * near: they clear it and run their AI. That is the pop-in right in front of
 * the bike. We drop their "bset #7,(a1)" so they stay visible while idle; the
 * AI still only starts at 10 segments, as before.
 */
static const unsigned kHideSites[3] = { 0x119B0, 0x11C3A, 0x11D8E };

static int g_holdReady;

static void NpcPreviewInit(void) {
    static const unsigned char bset[4] = { 0x08, 0xd1, 0x00, 0x07 };
    for (int i = 0; i < 3; i++) {
        unsigned char* q = M68K(kHideSites[i]);
        if (memcmp(q, bset, 4) == 0) { q[0] = 0x4e; q[1] = 0x71; q[2] = 0x4e; q[3] = 0x71; }  /* -> nop nop */
    }
    /*  movem.l d1/a0,-(a7) ; move.l a1,d1 ; subi.l #$FE0880,d1 ; lsr.l #7,d1
     *  lea NPC_HOLD,a0 ; tst.b (a0,d1.l) ; movem.l (a7)+,d1/a0 ; bne.s skip
     *  move.w d7,-(a7) ; jsr (a2) ; move.w (a7)+,d7 ; skip: rts            */
    static const unsigned char cave[38] = {
        0x48,0xe7,0x40,0x80, 0x22,0x09, 0x04,0x81,0x00,0xfe,0x08,0x80, 0xee,0x89,
        0x41,0xf9,0x00,0x03,0x24,0x00, 0x4a,0x30,0x18,0x00, 0x4c,0xdf,0x01,0x02, 0x66,0x06,
        0x3f,0x07, 0x4e,0x92, 0x3e,0x1f, 0x4e,0x75 };
    static const unsigned char call[6] = { 0x3f,0x07, 0x4e,0x92, 0x3e,0x1f };   /* move.w d7,-(a7); jsr (a2); move.w (a7)+,d7 */
    static const unsigned char jsr[6]  = { 0x4e,0xb9, 0x00,0x03,0x22,0x00 };   /* jsr NPC_CAVE */
    unsigned char *c = M68K(NPC_CAVE), *h = M68K(NPC_HOLD), *s1 = M68K(0xDCB2), *s2 = M68K(0xDD18);
    int caveFree = 1;
    for (int i = 0; i < 0x280; i++) if (c[i] != 0xff) caveFree = 0;
    if (memcmp(c, cave, sizeof(cave)) == 0) caveFree = 1;                      /* already installed */
    if (!caveFree) return;
    if (!((memcmp(s1, call, 6) == 0 || memcmp(s1, jsr, 6) == 0) && (memcmp(s2, call, 6) == 0 || memcmp(s2, jsr, 6) == 0))) return;
    memset(h, 0, OBJ_COUNT);
    memcpy(c, cave, sizeof(cave));
    memcpy(s1, jsr, 6);
    memcpy(s2, jsr, 6);
    g_holdReady = 1;
}

static void NpcPreviewFrame(void) {
    static int enabled = -1;
    if (enabled < 0) {          /* radikalb_fix.ini: [Npc] Preview=0 turns all of this off */
        char ini[MAX_PATH], *p;
        GetModuleFileNameA(NULL, ini, MAX_PATH);
        p = strrchr(ini, '\\'); strcpy(p ? p + 1 : ini, "radikalb_fix.ini");
        /* OFF by default: changing when NPCs are created/start breaks their
         * scripted timing (crossers, dodgers, groups), so the game keeps its
         * original NPC behaviour unless Preview=1 is set by hand. */
        enabled = GetPrivateProfileIntA("Npc", "Preview", 0, ini) != 0;
    }
    if (!enabled) return;
    if (M68K(kHideSites[0])[0] != 0x4e || !g_holdReady) { NpcPreviewInit(); if (M68K(kHideSites[0])[0] != 0x4e || !g_holdReady) return; }
    unsigned tz = R16(0xFE4E6C);                       /* number of timed zones */
    unsigned rtab = R32(0xFE4E62), rcnt = R16(0xFE4E66);
    if (rtab < 0x400 || rtab >= 0x200000 || rcnt == 0 || rcnt > 128 || tz > 256) return;
    int t = -1;
    for (int i = 0; i < 8; i++) if (g_areaTabs[i].tab == rtab) t = i;
    if (t < 0) {
        /* first time on this circuit: remember the rectangles (the table is in
         * ROM, it stays modified) and widen them, once */
        for (int i = 0; i < 8 && t < 0; i++) if (!g_areaTabs[i].tab) t = i;
        if (t < 0) return;
        g_areaTabs[t].tab = rtab; g_areaTabs[t].cnt = rcnt;
        for (unsigned r = 0; r < rcnt; r++) {
            /* Areas also create invisible logic objects (e.g. the invisible walls
             * at shortcut exits; types whose model, LOD-table word at 0x12F66,
             * is 0). Created early they catch the bike -> it gets moved. Only
             * widen areas whose objects all have a model. */
            unsigned list = R32(rtab + 16 * r + 8) + 0x100000, n = R16(list), logic = 0;
            if (list >= 0x200000 || n > 64) logic = 1;
            for (unsigned i = 0; i < n && !logic; i++) {
                unsigned ti = R16(list + 2 + 16 * i);
                if (ti >= 512 || (R16(0x12F66 + 32 * ti) & 0x0fff) == 0) logic = 1;
            }
            for (int k = 0; k < 4; k++) g_areaTabs[t].orig[r][k] = (short)R16(rtab + 16 * r + 2 * k);
            if (logic) continue;
            for (int k = 0; k < 4; k++) {
                int v = (short)R16(rtab + 16 * r + 2 * k);
                g_areaTabs[t].orig[r][k] = (short)v;
                v += (k & 1) ? NPC_AREA_MARGIN : -NPC_AREA_MARGIN;   /* min - m, max + m */
                if (v > 32767) v = 32767; if (v < -32767) v = -32767;
                W16(rtab + 16 * r + 2 * k, (unsigned short)v);
            }
        }
    }
    rcnt = g_areaTabs[t].cnt;
    int bx = (short)R16(OBJ_TABLE + 0x10), bz = (short)R16(OBJ_TABLE + 0x18);

    unsigned char* hold = M68K(NPC_HOLD);
    for (int s = 1; s < OBJ_COUNT; s++) {               /* slot 0 is the bike */
        unsigned o = OBJ_TABLE + 0x80 * s;
        unsigned char flags = *M68K(o + 0x49);
        int zone = (short)R16(o + 0x50);
        int spawned = (flags & 0x81) == 0x81 && zone >= (int)tz && (unsigned)(zone - tz) < rcnt;
        unsigned id = spawned ? 0x80000000u | ((unsigned)zone << 16) | R16(o + 0x60) : 0;
        int isFar = 0;
        if (spawned) {
            /* only visible models (type and LOD set; invisible logic objects keep
             * running), and only while the bike is still far from them */
            int dx = (short)R16(o + 0x10) - bx, dz = (short)R16(o + 0x18) - bz;
            isFar = (R16(o) & 0x0fff) != 0 && R16(o + 0x52) != 0
               && (long long)dx * dx + (long long)dz * dz > (long long)NPC_RELEASE_DIST * NPC_RELEASE_DIST
               && (*M68K(0xFE4E72 + zone) & 3) != 0;     /* zone still loaded: let the game unload it */
        }
        if (id && id != g_seenId[s] && isFar) g_holdId[s] = id;   /* created ahead of the bike: hold */
        g_seenId[s] = id;
        if (g_holdId[s] && (g_holdId[s] != id || !isFar)) g_holdId[s] = 0;   /* bike close / gone: release for good */
        hold[s] = g_holdId[s] ? 1 : 0;
    }
}

#ifndef LIVE_PATCH
#include "link.c"
#include "input_launcher.c"
#include "ssmenu.c"
#endif

/* A crash inside Windows itself (ntdll): one line per crash in radikalb_crash.log, with the
   modules found on the stack, so the program that caused it can be named (e.g. a capture tool) */
static void CrashMod(char* out, int n, DWORD a) {
    HMODULE m = NULL; char f[MAX_PATH]; out[0] = 0;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) || !m) return;
    if (!GetModuleFileNameA(m, f, sizeof f)) return;
    char* b = strrchr(f, 92); wsprintfA(out, "%s+%X", b ? b + 1 : f, (unsigned)(a - (DWORD)m)); (void)n;
}
static LONG CALLBACK CrashVeh(EXCEPTION_POINTERS* ep) {
    static volatile LONG once;
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    HMODULE nt = GetModuleHandleA("ntdll.dll"), m = NULL;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)ep->ExceptionRecord->ExceptionAddress, &m) || m != nt) return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedExchange(&once, 1)) return EXCEPTION_CONTINUE_SEARCH;
    char path[MAX_PATH], *q; GetModuleFileNameA(NULL, path, MAX_PATH); q = strrchr(path, 92); strcpy(q ? q + 1 : path, "radikalb_crash.log");
    HANDLE f = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return EXCEPTION_CONTINUE_SEARCH;
    char b[4096], t[160]; int n; DWORD w; SYSTEMTIME st; GetLocalTime(&st); CONTEXT* c = ep->ContextRecord;
    CrashMod(t, sizeof t, c->Eip);
    n = wsprintfA(b, "%04d-%02d-%02d %02d:%02d:%02d thread %u at %s eax=%08X ecx=%08X edi=%08X esi=%08X addr=%08X stack:",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, (unsigned)GetCurrentThreadId(), t,
                  (unsigned)c->Eax, (unsigned)c->Ecx, (unsigned)c->Edi, (unsigned)c->Esi, (unsigned)ep->ExceptionRecord->ExceptionInformation[1]);
    DWORD* sp = (DWORD*)c->Esp; int k = 0;
    for (int i = 0; i < 1024 && k < 24 && n < (int)sizeof b - 200; i++) {
        if (IsBadReadPtr(sp + i, 4)) break;
        DWORD v = sp[i]; MEMORY_BASIC_INFORMATION mb;
        if (v < 0x10000 || !VirtualQuery((void*)v, &mb, sizeof mb) || !(mb.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE))) continue;
        CrashMod(t, sizeof t, v); if (!t[0]) wsprintfA(t, "?%08X", (unsigned)v);
        n += wsprintfA(b + n, " %s", t); k++;
    }
    b[n++] = 13; b[n++] = 10; WriteFile(f, b, n, &w, NULL); CloseHandle(f);
    return EXCEPTION_CONTINUE_SEARCH;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
        AddVectoredExceptionHandler(0, CrashVeh);
        InstallDebugBreakFix();
        InstallDepthHook();
        WidenXClamp();
        FixTextureCache();
        InstallSkyExtend();
        InstallAudio();
#ifdef LIVE_PATCH
        g_cullScale = *PLANE_XMAX > 288.0f ? *PLANE_XMAX / 288.0f : 1.0f;
#endif
        CullSetCone();
        { char t[8]; g_cullTest = GetEnvironmentVariableA("RB_CULLTEST", t, sizeof t) > 0; }
        CullSetCone();
        {   char ti[MAX_PATH], *tp; GetModuleFileNameA(NULL, ti, MAX_PATH);
            tp = strrchr(ti, '\\'); strcpy(tp ? tp + 1 : ti, "radikalb_fix.ini"); InstallTextures(ti); }
        InstallCullHook();
        RemoveVertexOutcodes();
        {   char ni[MAX_PATH], *np, v[16]; GetModuleFileNameA(NULL, ni, MAX_PATH);
            np = strrchr(ni, 92); strcpy(np ? np + 1 : ni, "radikalb_fix.ini");
            GetPrivateProfileStringA("Video", "Renderer", "native", v, sizeof v, ni);
            g_natOn = lstrcmpiA(v, "original") != 0;           /* native unless asked otherwise (falls back by itself) */
            if (GetEnvironmentVariableA("RB_NATIVE", v, sizeof v)) g_natOn = v[0] == '1';
            g_natMsaa = GetPrivateProfileIntA("Video", "Antialiasing", 0, ni);
            g_natVsync = GetPrivateProfileIntA("Video", "VSync", 1, ni) != 0;
            g_natHz = GetPrivateProfileIntA("Video", "RefreshRate", 0, ni);
            g_natScale = GetPrivateProfileIntA("Video", "InternalScale", 100, ni);
            g_natSharp = GetPrivateProfileIntA("Video", "Sharpness", 0, ni); if (g_natSharp < 0) g_natSharp = 0; if (g_natSharp > 100) g_natSharp = 100;
            g_hudScale = GetPrivateProfileIntA("Video", "HudScale", 100, ni);
            if (GetEnvironmentVariableA("RB_HUD", v, sizeof v)) g_hudScale = atoi(v);
            if (g_hudScale < 30 || g_hudScale > 200) g_hudScale = 100;
            g_hudScorePos = GetPrivateProfileIntA("Video", "HudScorePos", 0, ni) & 3;
            g_hudRevPos = GetPrivateProfileIntA("Video", "HudRevPos", 0, ni) & 3;
            g_hudResults = GetPrivateProfileIntA("Video", "HudResults", 0, ni) == 1;
            if (GetEnvironmentVariableA("RB_HUDRES", v, sizeof v)) g_hudResults = v[0] == '1';
            if (GetEnvironmentVariableA("RB_HUDPOS", v, sizeof v)) { g_hudScorePos = (v[0] - '0') & 3; g_hudRevPos = (v[1] - '0') & 3; }
            g_natTestKeys = GetPrivateProfileIntA("Debug", "TestKeys", 0, ni) != 0;
            if (GetEnvironmentVariableA("RB_KEYS", v, sizeof v)) g_natTestKeys = 1; }
        InstallDrawDistHook();
        InstallRiskyObjects();
#ifdef LIVE_PATCH
        CreateThread(NULL, 0, DepthToggleThread, NULL, 0, NULL);
#else
        InstallInputAndLauncher();
        CreateThread(NULL, 0, FixThread, NULL, 0, NULL);
        CreateThread(NULL, 0, TimerFreezeThread, NULL, 0, NULL);
#endif
    }
    return TRUE;
}
