/*
 * New launcher + modern gamepad support + key remapping for Radikal Bikers.
 * (Included by dsound_proxy.c; everything runs inside DSOUND.dll.)
 *
 * Launcher: the game shows its old setup dialog with DialogBoxParamA (IAT slot
 * 0x47C144). We replace it with our own window: resolution from the game's own
 * D3D mode table, fullscreen or window AT that resolution, steering mode, and
 * remappable keyboard keys and gamepad buttons for every action. On "Gioca" we
 * write the same globals the old dialog wrote and return IDOK.
 *
 * Input: once per frame the game calls 0x4027E0, which polls fixed keys with
 * GetAsyncKeyState (IAT 0x47C138) into the arcade input bytes, and computes the
 * analog handlebar value at 0x483148 (0x10..0xF0, centre 0x80) from the arrow
 * keys or the mouse. We hook GetAsyncKeyState so every action answers to the
 * user's keyboard key OR gamepad button, and wrap 0x4027E0 to drive the
 * handlebar from the left stick (analog).
 *
 * Gamepads: XInput (Xbox and compatible pads, Steam Input) and, when no XInput
 * pad is connected, the Windows joystick API (DualSense, DualShock 4 and other
 * HID pads). Sony pads are mapped to the same buttons as an Xbox pad.
 */
#include <math.h>
#include <stdio.h>

/* ---------------------------------------------------------------- game data */
#define G_STEER_MODE   ((volatile int*)0x0B5CA5A4)   /* 0 keyboard, 1 mouse */
#define G_WINDOWED     ((volatile int*)0x0B5CA5B4)
#define G_FULLSCREEN   ((volatile int*)0x0048F004)
#define G_FS_FORMAT    ((volatile int*)0x0048F008)
#define G_SEL_W        ((volatile int*)0x0B5CA5A8)
#define G_SEL_H        ((volatile int*)0x0B5CA5AC)
#define G_SEL_FMT      ((volatile int*)0x0B5CA5B0)
#define G_MODE_COUNT   ((volatile unsigned*)0x0B5CA7BC)
#define G_MODE_TABLE   ((volatile int*)0x0B5CA7E0)    /* {w, h, refresh?, fmt} x count */
#define G_HWND         ((HWND*)0x0B5CA7B8)
#define G_HANDLEBAR    ((volatile int*)0x00483148)

#define IAT_GETASYNCKEYSTATE 0x0047C138
#define IAT_DIALOGBOXPARAMA  0x0047C144
#define INPUT_FUNC           0x004027E0
#define INPUT_CALL_SITE      0x0040B8DB   /* call 0x4027E0 */
#define INPUT_JMP_SITE       0x00408385   /* jmp  0x4027E0 (tail call) */

/* ------------------------------------------------------------------ actions */
enum { A_ACCEL, A_BRAKE, A_UP, A_VIEW, A_LEFT, A_RIGHT, A_START, A_COIN, A_PAUSE, A_MENU, NACT };
static int ScriptKey(int vk);
static volatile int g_nameEntry;
static const int      kGameVk[NACT]  = { VK_LCONTROL, VK_LMENU, VK_DOWN, VK_SPACE, VK_LEFT, VK_RIGHT, '1', '5', 'P', VK_F1 };
static const wchar_t* kActNameIt[NACT] = { L"Accelera", L"Frena", L"Manubrio su", L"Cambia visuale",
                                           L"Sterza a sinistra", L"Sterza a destra", L"Start", L"Gettone", L"Pausa", L"Menu salvataggi" };
static const wchar_t* kActNameEn[NACT] = { L"Accelerate", L"Brake", L"Handlebars up", L"Change view",
                                           L"Steer left", L"Steer right", L"Start", L"Coin", L"Pause", L"Save-state menu" };
#define kActName (g_lang ? kActNameEn : kActNameIt)
static const char*    kActKey[NACT]  = { "Accelerate", "Brake", "HandlebarsUp", "View", "Left", "Right",
                                         "Start", "Coin", "Pause", "Menu" };

/* gamepad codes: 1..23 logical (Xbox layout), 100+n raw button n of a generic pad */
enum { P_NONE = 0, P_A = 1, P_B, P_X, P_Y, P_LB, P_RB, P_LT, P_RT, P_BACK, P_START, P_LS, P_RS,
       P_DUP, P_DDOWN, P_DLEFT, P_DRIGHT, P_GUIDE, P_TOUCH, P_SL = 20, P_SR, P_SU, P_SD };
static const int kDefPad[NACT] = { P_RT, P_LT, P_A, P_Y, P_DLEFT, P_DRIGHT, P_START, P_BACK, P_LB, P_RS };

static struct {
    int key[NACT], pad[NACT];
    int width, height, windowed, steer;     /* steer: 0 keyboard/pad, 1 mouse, 2 the pad's gyroscope (steering and handlebars up), 3 only steering, 4 only up, 5 a steering wheel */
    int deadzone;                           /* percent */
    int gyAngle, gyUp;                      /* gyroscope: degrees for the full lock, for the front wheel all the way up */
    int whTravel;                           /* steering wheel: how much of its travel is the full lock, percent */
    int disp;                               /* 0 fullscreen, 1 window, 2 borderless */
    int aspect;                             /* index in kAspect, 0 = same as the screen */
    char monitor[40];                       /* "\\.\DISPLAYn", empty = primary */
    int padDev;                             /* 0 auto, 1..4 XInput slot, 100+n joystick n */
    char padDevName[80];
    int musVol;                             /* music volume, percent (external music) */
    int lang;                               /* launcher language: 0 auto (Windows), 1 Italian, 2 English */
    int linkId, linkUdp, linkPort;          /* cabinet link: 0 off / 1 / 2; udp = other PC */
    char linkPeer[64];                      /* other PC's address (udp) */
} g_cfg;

static char g_ini[MAX_PATH];
static int g_profile;                       /* 2 = second copy on this PC: own settings */
static int g_extractNow;                    /* launcher: "extract the music" chosen */
static int g_texExtractNow;                 /* launcher: "extract the textures" chosen */

static const float kAspect[] = { 0.0f, 4.0f / 3.0f, 16.0f / 10.0f, 16.0f / 9.0f, 64.0f / 27.0f, 32.0f / 9.0f };
static const wchar_t* kAspectNameIt[] = { L"Automatico (come lo schermo)", L"4:3 (originale)", L"16:10", L"16:9",
                                          L"21:9", L"32:9" };
static const wchar_t* kAspectNameEn[] = { L"Automatic (same as the screen)", L"4:3 (original)", L"16:10", L"16:9",
                                          L"21:9", L"32:9" };
#define kAspectName (g_lang ? kAspectNameEn : kAspectNameIt)
#define NASPECT 6

/*
 * Free play: the game has it, with 0 coins per credit in its test menu (F2, game assignments): "FREE PLAY" on the
 * screen, Start gives the credit. [Game] FreePlay=1 holds that setting at 0; Coins keeps what it was, put back when
 * the option is off (the game's own settings memory may have kept the 0).
 */
#define FP_COINS ((volatile unsigned char*)(0x06578200u + 0xFE42E8u))
static int g_freePlay, g_fpCoins = -1;
static void FreePlayFrame(void) {
    if (g_fpCoins < 0) {
        g_fpCoins = GetPrivateProfileIntA("Game", "Coins", 0, g_ini);
        if (g_fpCoins < 0 || g_fpCoins > 9) g_fpCoins = 0;
    }
    if (!FP_COINS[1] || !FP_COINS[4]) return;            /* the settings are not read yet */
    if (g_freePlay) {
        if (FP_COINS[0]) {
            if (g_fpCoins != FP_COINS[0]) { g_fpCoins = FP_COINS[0] > 9 ? 1 : FP_COINS[0]; char b[8]; wsprintfA(b, "%d", g_fpCoins); WritePrivateProfileStringA("Game", "Coins", b, g_ini); }
            FP_COINS[0] = 0;
        }
    } else if (!FP_COINS[0] && g_fpCoins > 0) FP_COINS[0] = (unsigned char)g_fpCoins;
}

static void CfgDefaults(void) {
    for (int i = 0; i < NACT; i++) { g_cfg.key[i] = kGameVk[i]; g_cfg.pad[i] = kDefPad[i]; }
    g_cfg.width = GetSystemMetrics(SM_CXSCREEN);
    g_cfg.height = GetSystemMetrics(SM_CYSCREEN);
    g_cfg.windowed = 0; g_cfg.steer = 0; g_cfg.deadzone = 15; g_cfg.gyAngle = 35; g_cfg.gyUp = 22; g_cfg.whTravel = 40;
    g_cfg.disp = 0; g_cfg.aspect = 0; g_cfg.monitor[0] = 0; g_cfg.padDev = 0; g_cfg.padDevName[0] = 0;
    g_cfg.linkId = 0; g_cfg.linkUdp = 1; g_cfg.linkPort = 27500; g_cfg.linkPeer[0] = 0;
    g_cfg.musVol = 100;
}

/* per-copy settings: sections Video/Input/Keyboard/Gamepad, or Video2/... for
   the second copy on this PC (missing keys fall back to the first copy's) */
static void CfgLoadSections(const char* suf) {
    char v[16], in[16], kb[16], gp[16];
    wsprintfA(v, "Video%s", suf); wsprintfA(in, "Input%s", suf); wsprintfA(kb, "Keyboard%s", suf); wsprintfA(gp, "Gamepad%s", suf);
    g_cfg.width    = GetPrivateProfileIntA(v, "Width", g_cfg.width, g_ini);
    g_cfg.height   = GetPrivateProfileIntA(v, "Height", g_cfg.height, g_ini);
    g_cfg.windowed = GetPrivateProfileIntA(v, "Windowed", g_cfg.windowed, g_ini);
    g_cfg.disp     = GetPrivateProfileIntA(v, "Display", g_cfg.windowed ? 1 : g_cfg.disp, g_ini);
    g_cfg.aspect   = GetPrivateProfileIntA(v, "Aspect", g_cfg.aspect, g_ini);
    GetPrivateProfileStringA(v, "Monitor", g_cfg.monitor, g_cfg.monitor, sizeof g_cfg.monitor, g_ini);
    g_cfg.steer    = GetPrivateProfileIntA(in, "SteerMode", g_cfg.steer, g_ini);
    g_cfg.deadzone = GetPrivateProfileIntA(in, "Deadzone", g_cfg.deadzone, g_ini);
    g_cfg.gyAngle  = GetPrivateProfileIntA(in, "GyroAngle", g_cfg.gyAngle, g_ini);
    g_cfg.gyUp     = GetPrivateProfileIntA(in, "GyroUpAngle", g_cfg.gyUp, g_ini);
    g_cfg.whTravel = GetPrivateProfileIntA(in, "WheelTravel", g_cfg.whTravel, g_ini);
    for (int i = 0; i < NACT; i++) {
        g_cfg.key[i] = GetPrivateProfileIntA(kb, kActKey[i], g_cfg.key[i], g_ini);
        g_cfg.pad[i] = GetPrivateProfileIntA(gp, kActKey[i], g_cfg.pad[i], g_ini);
    }
    /* (a file of before: Pause had no button on the gamepad. Now LB, if it is free; cleared on purpose later it stays so) */
    if (!GetPrivateProfileIntA(gp, "PauseSet", 0, g_ini) && g_cfg.pad[A_PAUSE] == P_NONE) {
        int used = 0;
        for (int i = 0; i < NACT; i++) used |= g_cfg.pad[i] == P_LB;
        if (!used) g_cfg.pad[A_PAUSE] = P_LB;
    }
    g_cfg.padDev = GetPrivateProfileIntA(gp, "Device", g_cfg.padDev, g_ini);
    GetPrivateProfileStringA(gp, "DeviceName", g_cfg.padDevName, g_cfg.padDevName, sizeof g_cfg.padDevName, g_ini);
}

static void CfgLoadProfile(void) {
    int key[NACT], pad[NACT];
    memcpy(key, g_cfg.key, sizeof key); memcpy(pad, g_cfg.pad, sizeof pad);
    for (int i = 0; i < NACT; i++) { g_cfg.key[i] = kGameVk[i]; g_cfg.pad[i] = kDefPad[i]; }
    g_cfg.width = GetSystemMetrics(SM_CXSCREEN); g_cfg.height = GetSystemMetrics(SM_CYSCREEN);
    g_cfg.windowed = 0; g_cfg.steer = 0; g_cfg.deadzone = 15; g_cfg.gyAngle = 35; g_cfg.gyUp = 22; g_cfg.whTravel = 40;
    g_cfg.disp = 0; g_cfg.aspect = 0; g_cfg.monitor[0] = 0; g_cfg.padDev = 0; g_cfg.padDevName[0] = 0;
    CfgLoadSections("");
    if (g_profile == 2) CfgLoadSections("2");
    if (g_cfg.deadzone < 0 || g_cfg.deadzone > 60) g_cfg.deadzone = 15;
    if (g_cfg.steer < 0 || g_cfg.steer > 5) g_cfg.steer = 0;
    if (g_cfg.whTravel < 10 || g_cfg.whTravel > 100) g_cfg.whTravel = 40;
    if (g_cfg.gyAngle < 10 || g_cfg.gyAngle > 80) g_cfg.gyAngle = 35;
    if (g_cfg.gyUp < 12 || g_cfg.gyUp > 60) g_cfg.gyUp = 22;
    if (g_cfg.disp < 0 || g_cfg.disp > 2) g_cfg.disp = 0;
    if (g_cfg.aspect < 0 || g_cfg.aspect >= NASPECT) g_cfg.aspect = 0;
    if (g_cfg.padDev < 0 || (g_cfg.padDev > 4 && g_cfg.padDev < 100) || g_cfg.padDev > 115) g_cfg.padDev = 0;
    g_cfg.windowed = g_cfg.disp != 0;
    (void)key; (void)pad;
}

/* language: chosen in the launcher, else the Windows display language */
static void LangApply(void) {
    g_lang = g_cfg.lang == 1 ? 0 : g_cfg.lang == 2 ? 1 : PRIMARYLANGID(GetUserDefaultUILanguage()) != LANG_ITALIAN;
}

static void CfgLoad(void) {
    char* p;
    GetModuleFileNameA(NULL, g_ini, MAX_PATH);
    p = strrchr(g_ini, '\\'); strcpy(p ? p + 1 : g_ini, "radikalb_fix.ini");
    CfgDefaults();
    CfgLoadProfile();
    char mode[16], peer[64];
    char lang[16];
    GetPrivateProfileStringA("Launcher", "Language", "auto", lang, sizeof lang, g_ini);
    g_cfg.lang = !lstrcmpiA(lang, "it") ? 1 : !lstrcmpiA(lang, "en") ? 2 : 0;
    LangApply();
    g_freePlay = GetPrivateProfileIntA("Game", "FreePlay", 0, g_ini) != 0;
    g_cfg.musVol = GetPrivateProfileIntA("Audio", "MusicVolume", 100, g_ini);
    if (g_cfg.musVol < 0 || g_cfg.musVol > 200) g_cfg.musVol = 100;
    g_cfg.linkId = GetPrivateProfileIntA("Link", "Id", 0, g_ini);
    if (g_cfg.linkId < 0 || g_cfg.linkId > 2) g_cfg.linkId = 0;
    GetPrivateProfileStringA("Link", "Mode", "udp", mode, sizeof mode, g_ini);
    g_cfg.linkUdp = lstrcmpiA(mode, "local") != 0;
    g_cfg.linkPort = GetPrivateProfileIntA("Link", "Port", 27500, g_ini);
    if (g_cfg.linkPort < 1 || g_cfg.linkPort > 65535) g_cfg.linkPort = 27500;
    /* stored as ip:port, shown as just the ip when the port is the same */
    GetPrivateProfileStringA("Link", "Peer", "", peer, sizeof peer, g_ini);
    char* c = strchr(peer, ':');
    if (c && atoi(c + 1) == g_cfg.linkPort) *c = 0;
    lstrcpynA(g_cfg.linkPeer, peer, sizeof g_cfg.linkPeer);
}

static void PutInt(const char* sec, const char* key, int v) {
    char b[16]; wsprintfA(b, "%d", v); WritePrivateProfileStringA(sec, key, b, g_ini);
}

static void CfgSaveProfile(void) {
    const char* suf = g_profile == 2 ? "2" : "";
    char v[16], in[16], kb[16], gp[16];
    wsprintfA(v, "Video%s", suf); wsprintfA(in, "Input%s", suf); wsprintfA(kb, "Keyboard%s", suf); wsprintfA(gp, "Gamepad%s", suf);
    PutInt(v, "Width", g_cfg.width);   PutInt(v, "Height", g_cfg.height);
    PutInt(v, "Windowed", g_cfg.disp != 0);
    PutInt(v, "Display", g_cfg.disp); PutInt(v, "Aspect", g_cfg.aspect);
    WritePrivateProfileStringA(v, "Monitor", g_cfg.monitor, g_ini);
    PutInt(in, "SteerMode", g_cfg.steer); PutInt(in, "Deadzone", g_cfg.deadzone); PutInt(in, "GyroAngle", g_cfg.gyAngle); PutInt(in, "GyroUpAngle", g_cfg.gyUp); PutInt(in, "WheelTravel", g_cfg.whTravel);
    for (int i = 0; i < NACT; i++) {
        PutInt(kb, kActKey[i], g_cfg.key[i]);
        PutInt(gp, kActKey[i], g_cfg.pad[i]);
    }
    PutInt(gp, "PauseSet", 1);
    PutInt(gp, "Device", g_cfg.padDev);
    WritePrivateProfileStringA(gp, "DeviceName", g_cfg.padDevName, g_ini);
}

static void CfgSave(void) {
    CfgSaveProfile();
    PutInt("Audio", "MusicVolume", g_cfg.musVol);
    PutInt("Game", "FreePlay", g_freePlay);
    WritePrivateProfileStringA("Launcher", "Language", g_cfg.lang == 1 ? "it" : g_cfg.lang == 2 ? "en" : "auto", g_ini);
    PutInt("Link", "Id", g_cfg.linkId);
    WritePrivateProfileStringA("Link", "Mode", g_cfg.linkUdp ? "udp" : "local", g_ini);
    PutInt("Link", "Port", g_cfg.linkPort);
    char peer[96];
    if (g_cfg.linkPeer[0] && !strchr(g_cfg.linkPeer, ':')) wsprintfA(peer, "%s:%d", g_cfg.linkPeer, g_cfg.linkPort);
    else lstrcpynA(peer, g_cfg.linkPeer, sizeof peer);
    WritePrivateProfileStringA("Link", "Peer", peer, g_ini);
}

/* ------------------------------------------------------------------ gamepad */
typedef struct { WORD wButtons; BYTE bLeftTrigger, bRightTrigger; SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY; } XPAD;
typedef struct { DWORD dwPacketNumber; XPAD Gamepad; } XSTATE;
typedef DWORD (WINAPI *XInputGetState_t)(DWORD, XSTATE*);

static struct {
    volatile LONG connected;
    volatile LONG mask;       /* bit c set = logical code c pressed */
    volatile LONG raw;        /* bit n set = generic button n+1 pressed */
    volatile LONG lx1000;     /* left stick x, -1000..1000 */
    volatile LONG ax[6];      /* the axes X Y Z R U V of a generic device (wheel, pedals), 0..1000 */
    volatile LONG generic;    /* neither XInput nor a Sony pad */
    wchar_t name[96];
} g_pad;

static XInputGetState_t g_xget;

static unsigned StickBits(float lx, float ly) {
    unsigned m = 0;
    if (lx < -0.5f) m |= 1u << P_SL;
    if (lx >  0.5f) m |= 1u << P_SR;
    if (ly >  0.5f) m |= 1u << P_SU;
    if (ly < -0.5f) m |= 1u << P_SD;
    return m;
}

static XSTATE g_xs;
static int XRead(DWORD slot) { return g_xget && g_xget(slot, &g_xs) == ERROR_SUCCESS; }

static void XApply(DWORD slot, int announce) {
    static const WORD xb[] = { 0x1000, 0x2000, 0x4000, 0x8000, 0x0100, 0x0200, 0, 0, 0x0020, 0x0010,
                               0x0040, 0x0080, 0x0001, 0x0002, 0x0004, 0x0008 };
    unsigned m = 0;
    for (int c = P_A; c <= P_DRIGHT; c++) if (xb[c - 1] && (g_xs.Gamepad.wButtons & xb[c - 1])) m |= 1u << c;
    if (g_xs.Gamepad.bLeftTrigger  > 60) m |= 1u << P_LT;
    if (g_xs.Gamepad.bRightTrigger > 60) m |= 1u << P_RT;
    float lx = g_xs.Gamepad.sThumbLX / 32767.0f, ly = g_xs.Gamepad.sThumbLY / 32767.0f;
    m |= StickBits(lx, ly);
    g_pad.mask = (LONG)m; g_pad.raw = 0; g_pad.generic = 0;
    g_pad.lx1000 = (LONG)(fmaxf(-1.0f, fminf(1.0f, lx)) * 1000.0f);
    if (announce) wsprintfW(g_pad.name, TR(L"Controller Xbox / XInput n.%u", L"Xbox / XInput controller #%u"), (unsigned)slot + 1);
}

/* the device the user picked: 0 automatic, 1..4 XInput slot, 100+n joystick n */
static int PollXInput(void) {
    static DWORD lastScan, connectedSlot = 0xFFFFFFFF;
    static int lastDev = -1;
    int dev = g_cfg.padDev;
    if (dev != lastDev) { lastDev = dev; connectedSlot = 0xFFFFFFFF; lastScan = 0; }
    if (!g_xget || dev >= 100) return 0;
    DWORD now = GetTickCount();
    if (dev >= 1 && dev <= 4) {                         /* this slot only */
        DWORD slot = (DWORD)dev - 1;
        if (connectedSlot == 0xFFFFFFFF && now - lastScan < 1000) return 0;
        if (XRead(slot)) { XApply(slot, connectedSlot != slot); connectedSlot = slot; return 1; }
        connectedSlot = 0xFFFFFFFF; lastScan = now;
        return 0;
    }
    if (connectedSlot == 0xFFFFFFFF && now - lastScan < 1000) return 0;   /* polling empty slots is slow */
    for (DWORD s = 0; s < 4; s++) {
        DWORD slot = connectedSlot != 0xFFFFFFFF ? connectedSlot : s;
        if (XRead(slot)) { XApply(slot, connectedSlot != slot); connectedSlot = slot; return 1; }
        if (connectedSlot != 0xFFFFFFFF) { connectedSlot = 0xFFFFFFFF; break; }
    }
    lastScan = now;
    return 0;
}

/* The joystick API often names a pad generically ("Microsoft PC joystick driver").
   The real name is the HID product string: found by vendor / product id among the
   HID devices (hid.dll and setupapi.dll loaded on demand); a few known pads as a
   fallback. Only for display: settings still match the pad as before. */
#include <setupapi.h>
static void JoyFriendlyName(const JOYCAPSW* caps, wchar_t* out, int n) {
    static struct { WORD vid, pid; wchar_t name[96]; } cache[8]; static int nc;
    for (int i = 0; i < nc; i++)
        if (cache[i].vid == caps->wMid && cache[i].pid == caps->wPid) { lstrcpynW(out, cache[i].name, n); return; }
    wchar_t found[96] = { 0 };
    HMODULE hid = LoadLibraryA("hid.dll"), sa = LoadLibraryA("setupapi.dll");
    typedef void (__stdcall *GetGuid_t)(GUID*);
    typedef BOOLEAN (__stdcall *GetAttr_t)(HANDLE, void*);
    typedef BOOLEAN (__stdcall *GetStr_t)(HANDLE, void*, ULONG);
    GetGuid_t getGuid = hid ? (GetGuid_t)GetProcAddress(hid, "HidD_GetHidGuid") : NULL;
    GetAttr_t getAttr = hid ? (GetAttr_t)GetProcAddress(hid, "HidD_GetAttributes") : NULL;
    GetStr_t getProd = hid ? (GetStr_t)GetProcAddress(hid, "HidD_GetProductString") : NULL;
    typedef HDEVINFO (__stdcall *ClassDevs_t)(const GUID*, PCWSTR, HWND, DWORD);
    typedef BOOL (__stdcall *EnumIf_t)(HDEVINFO, void*, const GUID*, DWORD, SP_DEVICE_INTERFACE_DATA*);
    typedef BOOL (__stdcall *IfDetail_t)(HDEVINFO, SP_DEVICE_INTERFACE_DATA*, SP_DEVICE_INTERFACE_DETAIL_DATA_W*, DWORD, DWORD*, void*);
    typedef BOOL (__stdcall *Destroy_t)(HDEVINFO);
    ClassDevs_t classDevs = sa ? (ClassDevs_t)GetProcAddress(sa, "SetupDiGetClassDevsW") : NULL;
    EnumIf_t enumIf = sa ? (EnumIf_t)GetProcAddress(sa, "SetupDiEnumDeviceInterfaces") : NULL;
    IfDetail_t ifDetail = sa ? (IfDetail_t)GetProcAddress(sa, "SetupDiGetDeviceInterfaceDetailW") : NULL;
    Destroy_t destroy = sa ? (Destroy_t)GetProcAddress(sa, "SetupDiDestroyDeviceInfoList") : NULL;
    if (getGuid && getAttr && getProd && classDevs && enumIf && ifDetail && destroy) {
        GUID g; getGuid(&g);
        HDEVINFO di = classDevs(&g, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        if (di != INVALID_HANDLE_VALUE) {
            SP_DEVICE_INTERFACE_DATA ifd; ifd.cbSize = sizeof ifd;
            for (DWORD k = 0; !found[0] && enumIf(di, NULL, &g, k, &ifd); k++) {
                union { SP_DEVICE_INTERFACE_DETAIL_DATA_W d; char raw[1024]; } det;
                det.d.cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
                if (!ifDetail(di, &ifd, &det.d, sizeof det, NULL, NULL)) continue;
                HANDLE h = CreateFileW(det.d.DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
                if (h == INVALID_HANDLE_VALUE) continue;
                struct { ULONG size; USHORT vid, pid, ver; } at = { sizeof at, 0, 0, 0 };
                if (getAttr(h, &at) && at.vid == caps->wMid && at.pid == caps->wPid) {
                    wchar_t ps[128] = { 0 };
                    if (getProd(h, ps, sizeof ps) && ps[0]) lstrcpynW(found, ps, 96);
                }
                CloseHandle(h);
            }
            destroy(di);
        }
    }
    if (!found[0] && caps->wMid == 0x054C) {            /* Sony, if the HID name was not available */
        static const struct { WORD pid; const wchar_t* n; } kSony[] = {
            { 0x0CE6, L"DualSense Wireless Controller" }, { 0x0DF2, L"DualSense Edge Wireless Controller" },
            { 0x05C4, L"DualShock 4 Wireless Controller" }, { 0x09CC, L"DualShock 4 Wireless Controller" },
            { 0x0BA0, L"DualShock 4 USB Wireless Adaptor" } };
        for (unsigned i = 0; i < sizeof kSony / sizeof kSony[0]; i++) if (kSony[i].pid == caps->wPid) lstrcpyW(found, kSony[i].n);
    }
    if (!found[0]) lstrcpynW(found, caps->szPname, 96);
    if (nc < 8) { cache[nc].vid = caps->wMid; cache[nc].pid = caps->wPid; lstrcpyW(cache[nc].name, found); nc++; }
    lstrcpynW(out, found, n);
}

#include "gyro.c"

static int JoyIsXInputTwin(const wchar_t* n) {
    wchar_t u[96]; lstrcpynW(u, n, 96); CharUpperW(u);
    return wcsstr(u, L"XBOX") || wcsstr(u, L"XINPUT");
}

static int PollJoystick(void) {
    static UINT joyId = 0xFFFFFFFF; static int sony; static DWORD lastScan; static int lastDev = -1;
    JOYINFOEX ji;
    int dev = g_cfg.padDev;
    if (dev != lastDev) { lastDev = dev; joyId = 0xFFFFFFFF; lastScan = 0; }
    if (dev >= 1 && dev <= 4) return 0;                  /* an XInput pad was picked */
    DWORD now = GetTickCount();
    if (joyId == 0xFFFFFFFF) {
        if (now - lastScan < 1000) return 0;
        lastScan = now;
        UINT n = joyGetNumDevs();
        UINT want = dev >= 100 ? (UINT)(dev - 100) : 0xFFFFFFFF;
        for (int pass = 0; pass < 2 && joyId == 0xFFFFFFFF; pass++) {
            for (UINT i = 0; i < n && i < 16; i++) {
                if (want != 0xFFFFFFFF && pass == 0 && i != want) continue;
                ji.dwSize = sizeof(ji); ji.dwFlags = JOY_RETURNALL;
                if (joyGetPosEx(i, &ji) != JOYERR_NOERROR) continue;
                JOYCAPSW caps;
                if (joyGetDevCapsW(i, &caps, sizeof(caps)) != JOYERR_NOERROR) continue;
                if (want != 0xFFFFFFFF && g_cfg.padDevName[0]) {     /* same model as picked */
                    wchar_t wn[80]; MultiByteToWideChar(CP_UTF8, 0, g_cfg.padDevName, -1, wn, 80);
                    if (lstrcmpW(wn, caps.szPname)) continue;
                }
                joyId = i;
                sony = caps.wMid == 0x054C;
                if (GyroKnown(caps.wMid, caps.wPid)) { g_gy.vid = caps.wMid; g_gy.pid = caps.wPid; } else g_gy.vid = g_gy.pid = 0;
                JoyFriendlyName(&caps, g_pad.name, 80);
                break;
            }
            if (want == 0xFFFFFFFF) break;               /* automatic: one pass */
        }
        if (joyId == 0xFFFFFFFF) return 0;
    }
    ji.dwSize = sizeof(ji); ji.dwFlags = JOY_RETURNALL;
    if (joyGetPosEx(joyId, &ji) != JOYERR_NOERROR) { joyId = 0xFFFFFFFF; return 0; }

    float lx = ((float)ji.dwXpos - 32767.5f) / 32767.5f, ly = (32767.5f - (float)ji.dwYpos) / 32767.5f;
    unsigned m = StickBits(lx, ly), raw = (unsigned)ji.dwButtons;
    if (ji.dwPOV != JOY_POVCENTERED) {
        DWORD a = ji.dwPOV;
        if (a >= 31500 || a <= 4500)  m |= 1u << P_DUP;
        if (a >= 4500 && a <= 13500)  m |= 1u << P_DRIGHT;
        if (a >= 13500 && a <= 22500) m |= 1u << P_DDOWN;
        if (a >= 22500 && a <= 31500) m |= 1u << P_DLEFT;
    }
    if (sony) {
        /* DualSense / DualShock 4 HID button order */
        static const int map[14] = { P_X, P_A, P_B, P_Y, P_LB, P_RB, P_LT, P_RT, P_BACK, P_START, P_LS, P_RS, P_GUIDE, P_TOUCH };
        for (int b = 0; b < 14; b++) if (raw & (1u << b)) m |= 1u << map[b];
        raw = 0;
    }
    {
        const DWORD pos[6] = { ji.dwXpos, ji.dwYpos, ji.dwZpos, ji.dwRpos, ji.dwUpos, ji.dwVpos };
        for (int i = 0; i < 6; i++) g_pad.ax[i] = (LONG)(pos[i] > 65535 ? 1000 : pos[i] * 1000 / 65535);
        g_pad.generic = !sony;
    }
    g_pad.mask = (LONG)m; g_pad.raw = (LONG)raw;
    g_pad.lx1000 = (LONG)(fmaxf(-1.0f, fminf(1.0f, lx)) * 1000.0f);
    return 1;
}

/* test (RB_WHEELSIM="<from s>:<to s>:<wheel 0-1000>:<Y>:<R>,..."): a made-up wheel with pedals */
static int WheelSim(void) {
    static int init, n; static struct { float a, b; int x, y, r; } ev[16]; static DWORD t0;
    if (!init) {
        char e[400]; init = 1; t0 = GetTickCount();
        if (GetEnvironmentVariableA("RB_WHEELSIM", e, sizeof e)) for (char* c = e; c && *c && n < 16; ) {
            if (sscanf(c, "%f:%f:%d:%d:%d", &ev[n].a, &ev[n].b, &ev[n].x, &ev[n].y, &ev[n].r) == 5) n++;
            c = strchr(c, ','); if (c) c++;
        }
    }
    if (!n) return 0;
    float t = (GetTickCount() - t0) / 1000.0f; int x = 500, y = 1000, r = 1000;
    for (int i = 0; i < n; i++) if (t >= ev[i].a && t < ev[i].b) { x = ev[i].x; y = ev[i].y; r = ev[i].r; }
    g_pad.mask = g_pad.raw = 0; g_pad.generic = 1; g_pad.ax[0] = x; g_pad.ax[1] = y; g_pad.ax[3] = r; g_pad.lx1000 = (x - 500) * 2;
    lstrcpyW(g_pad.name, L"RB_WHEELSIM");
    return 1;
}

static int PadDown(int code) {
    if (!g_pad.connected || code == P_NONE) return 0;
    if (code >= 200) {                                   /* half an axis: 200 + 2 axis + (1: towards the high end); pedals */
        int a = (code - 200) >> 1; if (a > 5 || !g_pad.generic) return 0;
        return code & 1 ? g_pad.ax[a] > 580 : g_pad.ax[a] < 420;
    }
    if (code >= 100) return code - 100 >= 1 && code - 100 <= 32 && (g_pad.raw & (1u << (code - 101)));
    return code < 32 && (g_pad.mask & (1u << code));
}

static int ScriptKey(int vk);
static void PostGameKey(int vk) {
    HWND h = *G_HWND;
    if (!h || !IsWindow(h)) return;
    PostMessageA(h, WM_KEYDOWN, vk, 0x00000001);
    PostMessageA(h, WM_KEYUP, vk, 0xC0000001);
}

static DWORD WINAPI PadThread(LPVOID unused) {
    (void)unused;
    HMODULE x = LoadLibraryA("xinput1_4.dll");
    if (!x) x = LoadLibraryA("xinput1_3.dll");
    if (!x) x = LoadLibraryA("xinput9_1_0.dll");
    if (x) g_xget = (XInputGetState_t)GetProcAddress(x, "XInputGetState");
    timeBeginPeriod(1);
    int pauseWas = 0;
    for (;;) {
        int ok = PollXInput();
        if (!ok) ok = PollJoystick();
        if (WheelSim()) ok = 1;
        g_pad.connected = ok;
        g_gy.on = g_cfg.steer >= 2 && g_cfg.steer <= 4;
        if (!ok) { g_pad.mask = 0; g_pad.raw = 0; g_pad.lx1000 = 0; }

        /* Pause: the game toggles it on WM_KEYDOWN 'P' in its window procedure */
        int pauseNow = PadDown(g_cfg.pad[A_PAUSE]);
        if (g_cfg.key[A_PAUSE] && g_cfg.key[A_PAUSE] != 'P')
            pauseNow |= GameHasFocus() && (GetAsyncKeyState(g_cfg.key[A_PAUSE]) & 0x8000);
        pauseNow |= ScriptKey('P');                  /* (test: RB_INPUTSCRIPT) */
        if (pauseNow && !pauseWas) PostGameKey('P');
        pauseWas = pauseNow;
        /* the save-state menu */
        static int menuWas;
        int menuNow = PadDown(g_cfg.pad[A_MENU]) || (g_cfg.key[A_MENU] && !(g_nameEntry && g_cfg.key[A_MENU] >= 'A' && g_cfg.key[A_MENU] <= 'Z') && GameHasFocus() && (GetAsyncKeyState(g_cfg.key[A_MENU]) & 0x8000)) || ScriptKey(VK_F1);
        if (menuNow && !menuWas) g_ssMenuReq = 1;
        menuWas = menuNow;
        Sleep(4);
    }
    return 0;
}

/* -------------------------------------------------------------- input hooks */
typedef SHORT (WINAPI *GAKS_t)(int);
static GAKS_t g_realGAKS;

/* test hook: with RB_TESTKEYS=<name> in the environment, a 256-byte shared
   memory "Local\<name>" holds extra "pressed" game keys (for automated tests
   that must not take the focus away from other windows). Off otherwise. */
static volatile unsigned char* TestKeys(void) {
    static int init; static volatile unsigned char* p;
    if (!init) {
        char name[64], full[80];
        init = 1;
        if (GetEnvironmentVariableA("RB_TESTKEYS", name, sizeof name)) {
            wsprintfA(full, "Local\\%s", name);
            HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 256, full);
            if (h) p = (volatile unsigned char*)MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, 256);
        }
    }
    return p;
}

/* test: RB_INPUTSCRIPT="<seconds>:<key char or hex vk>[:<seconds held>],..." presses game keys at set times */
static int ScriptKey(int vk) {
    static int init, n; static DWORD t0; static struct { DWORD at, len; int vk; } ev[32];
    if (!init) {
        char e[512]; init = 1; t0 = GetTickCount();
        if (GetEnvironmentVariableA("RB_INPUTSCRIPT", e, sizeof e)) {
            char* p = e;
            while (*p && n < 32) {
                float at = (float)atof(p); while (*p && *p != ':') p++; if (*p) p++;
                int k = (p[0] == '0' && p[1] == 'x') ? (int)strtol(p, NULL, 16) : (unsigned char)p[0];
                while (*p && *p != ':' && *p != ',') p++;
                float len = 0.4f; if (*p == ':') { p++; len = (float)atof(p); while (*p && *p != ',') p++; }
                if (*p == ',') p++;
                ev[n].at = (DWORD)(at * 1000); ev[n].len = (DWORD)(len * 1000); ev[n].vk = k; n++;
            }
        }
    }
    DWORD t = GetTickCount() - t0;
    for (int i = 0; i < n; i++) if (ev[i].vk == vk && t >= ev[i].at && t < ev[i].at + ev[i].len) return 1;
    return 0;
}

static int g_gyUpNow;                            /* the gyroscope holds the handlebars up (GyroWheelie) */
static volatile int g_nameEntry;                 /* the initials are being written (NameKeys) */
static SHORT WINAPI HookGetAsyncKeyState(int vk) {
    for (int a = 0; a < NACT; a++) {
        if (kGameVk[a] != vk || a == A_PAUSE || a == A_MENU) continue;
        int letter = g_nameEntry && g_cfg.key[a] >= 'A' && g_cfg.key[a] <= 'Z';      /* (being typed: not a control) */
        volatile unsigned char* tk = TestKeys();
        int down = (tk && tk[vk & 0xFF]) || ScriptKey(vk);
        /* two copies on one PC: the keyboard drives the copy in front; a pad
           picked for this copy drives it even in the background */
        int focus = !g_lkOn || GameHasFocus();
        int padOk = focus || g_cfg.padDev != 0;
        down |= (focus && g_cfg.key[a] && !letter && (g_realGAKS(g_cfg.key[a]) & 0x8000)) || (padOk && PadDown(g_cfg.pad[a]));
        if (a == A_UP && focus) down |= g_gyUpNow;
        /* the biker select (ps1mod.c): Start twice; up/down are its own; no change of character once confirmed */
        if (a == A_START) down = PmStart(down);
        else if (a == A_UP && (g_pmPhase == 1 || g_pmPhase == 2)) down = 0;
        else if ((a == A_LEFT || a == A_RIGHT) && g_pmPhase >= 2) down = 0;
        return down ? (SHORT)0x8000 : 0;
    }
    return g_realGAKS(vk);
}

static int g_analogWas;
static int GyroSteers(void) { return (g_cfg.steer == 2 || g_cfg.steer == 3) && g_gy.ok; }

/*
 * The game's menus take one step when the handlebar passes a limit and the next after it came back: with the arrow
 * keys moving it 5 per frame that took a third of a second each way. On the pizza select, the biker select and the
 * initials (state $FE42DA 7, 9, 21, all at step $FE42DC 1) it goes there and back at once; nowhere else.
 */
static int MenuSteer(void) {
    static int stick;
    const volatile unsigned char* m = (volatile unsigned char*)(0x06578200u + 0xFE42DAu);
    int st = m[0] << 8 | m[1], step = m[2] << 8 | m[3];
    if (*G_STEER_MODE || step != 1 || (st != 7 && st != 9 && st != 21)) { stick = 0; return 0; }
    int dir = (HookGetAsyncKeyState(VK_RIGHT) & 0x8000 ? 1 : 0) - (HookGetAsyncKeyState(VK_LEFT) & 0x8000 ? 1 : 0);
    if (g_pad.connected && !(g_lkOn && !GameHasFocus() && g_cfg.padDev == 0)) {
        int x = g_pad.lx1000;
        if (g_cfg.steer == 5) x = x * 100 / g_cfg.whTravel;
        stick = x > 500 ? 1 : x < -500 ? -1 : abs(x) < 350 ? 0 : stick;
        if (!dir) dir = stick;
    } else stick = 0;
    static int tilt;                                     /* the pad turned like the handlebar: 14 degrees, and back under 8 */
    if (GyroSteers() && !(g_lkOn && !GameHasFocus())) {
        int r = g_gy.roll / 10;
        tilt = r > 14 ? 1 : r < -14 ? -1 : abs(r) < 8 ? 0 : tilt;
        if (!dir) dir = tilt;
    } else tilt = 0;
    g_analogWas = 0;
    *G_HANDLEBAR = dir > 0 ? 0xF0 : dir < 0 ? 0x10 : 0x80;
    return 1;
}

/*
 * The initials (state $FE42DA 21, step 1) from the keyboard: A-Z writes, Backspace takes the last one away, Enter ends.
 * $FE754B the three letters (0-25, $1A none), $FE754E which one is next, $FE7552 the letter on the wheel (29: END),
 * $FE755E what is left of the time, $FE0880 + $80 i the wheel's letters (+8: angle). After the third letter the wheel goes
 * to END, so that Start ends too. The game's own P (pause) is not looked at meanwhile.
 */
static void NameKeys(void) {
    static unsigned char was[256]; static int off; static DWORD ready;
    int on = PmRd(0xFE42DA) == 21 && PmRd(0xFE42DC) == 1;
    if (on != off) {                                     /* 401B36: cmp eax, 'P' in the window procedure's WM_KEYDOWN */
        unsigned char* p = (unsigned char*)0x00401B38; DWORD old;
        if (p[-2] == 0x83 && p[-1] == 0xF8 && (p[0] == 0x50 || p[0] == 0xFF) && VirtualProtect(p, 1, PAGE_EXECUTE_READWRITE, &old)) {
            p[0] = on ? 0xFF : 0x50;
            VirtualProtect(p, 1, old, &old); FlushInstructionCache(GetCurrentProcess(), p, 1);
        }
        off = on; ready = GetTickCount();
        for (int k = 0; k < 256; k++) was[k] = 1;         /* (what is held from before does not count) */
    }
    g_nameEntry = on;
    if (!on) return;
    volatile unsigned char* tk = TestKeys();
    int focus = GameHasFocus();
    for (int k = 0; k < 256; k++) {
        if (!(k >= 'A' && k <= 'Z') && k != VK_BACK && k != VK_RETURN) continue;
        int down = (focus && (g_realGAKS(k) & 0x8000)) || (tk && tk[k]);
        int edge = down && !was[k]; was[k] = (unsigned char)down;
        if (!edge || GetTickCount() - ready < 300) continue;
        int pos = (int)PmRd(0xFE754E); if (pos > 2) continue;
        volatile unsigned char* c = PM_68K(0xFE754B);
        if (k == VK_RETURN) { if (c[0] != 0x1A || c[1] != 0x1A || c[2] != 0x1A) PmWr(0xFE755E, 1); continue; }
        if (k == VK_BACK) {
            if (c[pos] == 0x1A && pos > 0) pos--;
            c[pos] = 0x1A; PmWr(0xFE754E, (unsigned)pos); continue;
        }
        c[pos] = (unsigned char)(k - 'A');
        if (pos < 2) PmWr(0xFE754E, (unsigned)pos + 1);
        else {
            PmWr(0xFE7552, 29); PmWr(0xFE7554, 1);            /* (one frame of turn left: the game places the letters in it) */
            for (int i = 0; i < 30; i++) PmWr(0xFE0888 + 0x80u * i, (unsigned)((29 - i) * 0x888 - (int)PmRd(0xFE7558)) & 0xFFFF);
        }
    }
}

/*
 * Handlebars up with the gyroscope. The game (68k $92B0) lifts the front wheel when the key goes down ($FE7A29 bit 3)
 * with the throttle open, no brake, the handlebar not at its end ($FE4C24 under $60 of $70); then $FE4C46 gives it 116
 * frames, counted only near the top speed ($FE4C4C, the thrust left, under $C), and $FE4C4A is the angle, 0 to $20.
 * With the gyroscope the time does not run out and the angle follows the pad; the game's other conditions stay.
 */
static int GyroRacing(void) {
    int st = (int)PmRd(0xFE42DA);
    return st != 7 && st != 9 && st != 21 && !g_pmPhase;
}
static void GyroWheelie(void) {
    static int up;
    float p = g_gy.pitch / 10.0f;
    int use = (g_cfg.steer == 2 || g_cfg.steer == 4) && g_gy.ok && GyroRacing() && (!g_lkOn || GameHasFocus());
    g_gyRace = GyroRacing() && PmRd(0xFE4C22);           /* (the throttle: a race being played) */
    up = use && p > (up ? 7.0f : 11.0f);
    g_gyUpNow = up;
    {   /* test (RB_WHLOG=<file>) */
        static HANDLE lf = (HANDLE)-2; if (lf == (HANDLE)-2) { char n[MAX_PATH]; lf = NULL; if (GetEnvironmentVariableA("RB_WHLOG", n, sizeof n)) lf = CreateFileA(n, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL); }
        if (lf) { char l[160]; DWORD w; wsprintfA(l, "%u state %d t %u angle %u steer %d gas %x brake %x up %x left %d bar %x\r\n", GetTickCount(), PmRd(0xFE42DA), PmRd(0xFE4C46), PmRd(0xFE4C4A), (short)PmRd(0xFE4C24), PmRd(0xFE4C22), PmRd(0xFE4C26), PmRd(0xFE4C28), (short)PmRd(0xFE4C4C), *G_HANDLEBAR); WriteFile(lf, l, lstrlenA(l), &w, NULL); }
    }
    if (!up) return;
    unsigned t = PmRd(0xFE4C46), a = PmRd(0xFE4C4A);
    if (!t && !a) PM_68K(0xFE7A29)[0] |= 8;              /* (the game forgets the key pressed when it could not lift) */
    if (t) PmWr(0xFE4C46, 0x74);
    float f = (p - 7) / (g_cfg.gyUp - 7); if (f > 1) f = 1;
    unsigned want = 6 + (unsigned)(f * (0x20 - 6));      /* the angle asked for: the game adds 2 a frame up to $20 */
    if (t && a > 4 && a > want) { unsigned n = a > want + 3 ? a - 3 : want; PmWr(0xFE4C4A, n < 4 ? 4 : n); }
}

static void __cdecl InputWrapper(void) {
    NameKeys();
    GyroWheelie();
    /* explosions (68k $10712): five frames of a white dome growing to the whole screen (models $FF-$103), and only
       then the fire ($104-$117) from small again: they start with the fire */
    if (PmRd(0x10712) == 0x32BC && PmRd(0x10714) == 0x00FF && PmRd(0x1073E) == 0x0C51) PmWr(0x10714, 0x0104);
    ((void (__cdecl*)(void))INPUT_FUNC)();
    NpcPreviewFrame();                 /* once per frame: NPCs shown early, held still */
    if (g_pmPhase >= 2) { *G_HANDLEBAR = 0x80; return; }
    if (MenuSteer()) return;
    if (!(g_pad.connected || (g_cfg.steer >= 2 && g_gy.ok)) || (g_lkOn && !GameHasFocus() && g_cfg.padDev == 0)) return;
    float x = g_pad.connected ? g_pad.lx1000 / 1000.0f : 0, dz = g_cfg.deadzone / 100.0f;
    int gyro = 0;
    if (g_cfg.steer == 5 && g_pad.connected && GyroRacing() && !((HookGetAsyncKeyState(VK_LEFT) | HookGetAsyncKeyState(VK_RIGHT)) & 0x8000)) {
        x = x * 100.0f / g_cfg.whTravel; dz = 0.02f; gyro = 2;        /* a wheel: where it is, the handlebar is */
        if (fabsf(x) <= dz) x = dz * 1.001f;
    } else if (GyroSteers() && fabsf(x) <= dz && GyroRacing()
        && !((HookGetAsyncKeyState(VK_LEFT) | HookGetAsyncKeyState(VK_RIGHT)) & 0x8000)) {   /* stick and keys come first */
        x = g_gy.roll / 10.0f / g_cfg.gyAngle; dz = 2.5f / g_cfg.gyAngle; gyro = 1;
        if (fabsf(x) <= dz) x = dz * 1.001f;             /* level: straight on, held there */
    }
    /* The handlebar must not jump: an instant full lock makes the bike skid
     * (tyre screech, like braking). Move toward the stick position at most
     * STEER_RATE per frame -- the arrow keys move it 5 per frame. */
    const int STEER_RATE = gyro == 2 ? 24 : 6;
    static int cur = 0x80;
    int target;
    if (fabsf(x) > dz) {
        float v = (fabsf(x) - dz) / (1.0f - dz);
        if (v > 1.0f) v = 1.0f;
        target = 0x80 + (int)((x < 0 ? -v : v) * 0x70);
        if (!g_analogWas) cur = *G_HANDLEBAR;     /* start from where keys/d-pad left it */
        g_analogWas = 1;
    } else if (g_analogWas) {
        if (PadDown(g_cfg.pad[A_LEFT]) || PadDown(g_cfg.pad[A_RIGHT])) { g_analogWas = 0; return; }
        target = 0x80;                            /* stick released: glide back to centre */
    } else {
        return;
    }
    if (target > cur + STEER_RATE) cur += STEER_RATE;
    else if (target < cur - STEER_RATE) cur -= STEER_RATE;
    else cur = target;
    *G_HANDLEBAR = cur < 0x10 ? 0x10 : cur > 0xF0 ? 0xF0 : cur;
    if (cur == 0x80 && target == 0x80) g_analogWas = 0;
}

/* ------------------------------------------------------------------ names */
static void KeyName(int vk, wchar_t* out, int n) {
    static const struct { int vk; const wchar_t *it, *en; } k[] = {
        { VK_LCONTROL, L"Ctrl sinistro", L"Left Ctrl" }, { VK_RCONTROL, L"Ctrl destro", L"Right Ctrl" },
        { VK_LMENU, L"Alt sinistro", L"Left Alt" }, { VK_RMENU, L"Alt destro (AltGr)", L"Right Alt (AltGr)" },
        { VK_LSHIFT, L"Shift sinistro", L"Left Shift" }, { VK_RSHIFT, L"Shift destro", L"Right Shift" },
        { VK_LEFT, L"Freccia sinistra", L"Left arrow" }, { VK_RIGHT, L"Freccia destra", L"Right arrow" },
        { VK_UP, L"Freccia su", L"Up arrow" }, { VK_DOWN, L"Freccia giù", L"Down arrow" },
        { VK_SPACE, L"Spazio", L"Space" }, { VK_RETURN, L"Invio", L"Enter" },
        { VK_BACK, L"Backspace", L"Backspace" }, { VK_TAB, L"Tab", L"Tab" }, { VK_INSERT, L"Ins", L"Insert" },
        { VK_DELETE, L"Canc", L"Delete" }, { VK_HOME, L"Home", L"Home" }, { VK_END, L"Fine", L"End" },
        { VK_PRIOR, L"Pag su", L"Page Up" }, { VK_NEXT, L"Pag giù", L"Page Down" } };
    if (!vk) { lstrcpynW(out, L"—", n); return; }
    for (unsigned i = 0; i < sizeof(k) / sizeof(k[0]); i++) if (k[i].vk == vk) { lstrcpynW(out, TR(k[i].it, k[i].en), n); return; }
    if (vk >= VK_F1 && vk <= VK_F24) { wsprintfW(out, L"F%d", vk - VK_F1 + 1); return; }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) { wsprintfW(out, TR(L"Tastierino %d", L"Numpad %d"), vk - VK_NUMPAD0); return; }
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    if (sc && GetKeyNameTextW((LONG)(sc << 16), out, n) > 0) return;
    wsprintfW(out, TR(L"Tasto 0x%02X", L"Key 0x%02X"), vk);
}

static void PadName(int c, wchar_t* out, int n) {
    static const wchar_t* nmIt[] = { L"—", L"A / Croce", L"B / Cerchio", L"X / Quadrato", L"Y / Triangolo",
        L"LB / L1", L"RB / R1", L"LT / L2", L"RT / R2", L"Back / Create", L"Start / Options", L"L3 (stick sx)",
        L"R3 (stick dx)", L"Croce direz. su", L"Croce direz. giù", L"Croce direz. sinistra",
        L"Croce direz. destra", L"Guide / PS", L"Touchpad", L"?", L"Stick sx a sinistra", L"Stick sx a destra",
        L"Stick sx su", L"Stick sx giù" };
    static const wchar_t* nmEn[] = { L"—", L"A / Cross", L"B / Circle", L"X / Square", L"Y / Triangle",
        L"LB / L1", L"RB / R1", L"LT / L2", L"RT / R2", L"Back / Create", L"Start / Options", L"L3 (left stick)",
        L"R3 (right stick)", L"D-pad up", L"D-pad down", L"D-pad left",
        L"D-pad right", L"Guide / PS", L"Touchpad", L"?", L"Left stick left", L"Left stick right",
        L"Left stick up", L"Left stick down" };
    const wchar_t** nm = g_lang ? nmEn : nmIt;
    if (c >= 200) { wsprintfW(out, TR(L"Asse %c %s (pedale)", L"Axis %c %s (pedal)"), "XYZRUV"[((c - 200) >> 1) % 6], c & 1 ? L"+" : L"-"); return; }
    if (c >= 100) { wsprintfW(out, TR(L"Pulsante %d", L"Button %d"), c - 100); return; }
    lstrcpynW(out, (c >= 0 && c < (int)(sizeof(nmIt) / sizeof(nmIt[0]))) ? nm[c] : L"?", n);
}

/* ---------------------------------------------------------------- launcher */
enum { ID_RES = 100, ID_FULL, ID_WIN, ID_STEER, ID_DZ, ID_PADNAME, ID_PLAY, ID_QUIT, ID_DEFAULTS, ID_HINT,
       ID_LKID, ID_LKMODE, ID_LKPEER, ID_LKPORT, ID_LKINFO, ID_BORD, ID_ASPECT, ID_MON, ID_VINFO, ID_PADDEV, ID_MUSVOL, ID_LANG, ID_EXTRACT,
       ID_TEXEXTRACT, ID_NATIVE, ID_AA, ID_HZ, ID_VSYNC, ID_HUD, ID_HUDSCORE, ID_HUDREV, ID_HUDRES, ID_FREEPLAY, ID_INTRES, ID_SHARP, ID_KEY0 = 200, ID_PAD0 = 300 };

static struct {
    HWND dzLbl; int dzGyro; LONG axBase[6];
    HWND wnd, res, full, win, steer, dz, padname, hint, keyBtn[NACT], padBtn[NACT];
    HWND lkId, lkMode, lkPeer, lkPort, lkInfo, lkPeerLbl, lkPortLbl;
    HWND bord, aspect, mon, vinfo, padDev, musVol, lang, native, aa, hz, vsync, hud, hudScore, hudRev, hudRes, freePlay, intRes, sharp;
    int hzList[24], nhz;
    int nmon; RECT monRc[8]; char monName[8][40];
    HFONT font, bold;
    int result;                 /* 0 running, 1 play, 2 quit, 3 rebuild (language changed) */
    int capture;                /* 0 none, 1 key, 2 pad */
    int capAct;
    LONG padShown;              /* pad state shown next to "Joypad:" (-1 = redraw) */
    BYTE keyBase[256];
    LONG padBase, rawBase;
    int resW[64], resH[64], resFmt[64], nres;
} L;

static void LRefreshButtons(void) {
    wchar_t s[96];
    for (int a = 0; a < NACT; a++) {
        if (L.capture == 1 && L.capAct == a) lstrcpyW(s, TR(L"Premi un tasto...", L"Press a key..."));
        else KeyName(g_cfg.key[a], s, 96);
        SetWindowTextW(L.keyBtn[a], s);
        if (L.capture == 2 && L.capAct == a) lstrcpyW(s, TR(L"Premi un pulsante...", L"Press a button..."));
        else PadName(g_cfg.pad[a], s, 96);
        SetWindowTextW(L.padBtn[a], s);
    }
}

static void LStartCapture(int kind, int act) {
    L.capture = kind; L.capAct = act;
    for (int vk = 0; vk < 256; vk++) L.keyBase[vk] = (g_realGAKS(vk) & 0x8000) ? 1 : 0;
    L.padBase = g_pad.mask; L.rawBase = g_pad.raw;
    for (int i = 0; i < 6; i++) L.axBase[i] = g_pad.ax[i];
    SetWindowTextW(L.hint, kind == 1 ? TR(L"Premi il tasto da assegnare.  Esc = annulla,  Canc = nessun tasto.",
                                          L"Press the key to assign.  Esc = cancel,  Delete = no key.")
                                     : TR(L"Premi il pulsante o il pedale.  Esc = annulla,  Canc = nessun pulsante.",
                                          L"Press the button or the pedal.  Esc = cancel,  Delete = no button."));
    SetFocus(L.wnd);
    LRefreshButtons();
}

static void LEndCapture(void) {
    L.capture = 0;
    SetWindowTextW(L.hint, TR(L"Clicca su un tasto o un pulsante per cambiarlo. Lo sterzo analogico usa sempre lo stick sinistro.",
                              L"Click a key or button to change it. Analog steering always uses the left stick."));
    LRefreshButtons();
}

static void LPollCapture(void) {
    if (!L.capture) return;
    if ((g_realGAKS(VK_ESCAPE) & 0x8000) && !L.keyBase[VK_ESCAPE]) { LEndCapture(); return; }
    if ((g_realGAKS(VK_DELETE) & 0x8000) && !L.keyBase[VK_DELETE]) {
        if (L.capture == 1) g_cfg.key[L.capAct] = 0; else g_cfg.pad[L.capAct] = P_NONE;
        LEndCapture(); return;
    }
    if (L.capture == 1) {
        for (int vk = 8; vk < 256; vk++) {
            if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_ESCAPE || vk == VK_DELETE) continue;
            int down = (g_realGAKS(vk) & 0x8000) != 0;
            if (!down) { L.keyBase[vk] = 0; continue; }
            if (L.keyBase[vk]) continue;
            g_cfg.key[L.capAct] = vk; LEndCapture(); return;
        }
    } else {
        unsigned m = (unsigned)g_pad.mask, r = (unsigned)g_pad.raw;
        for (int i = 1; g_pad.generic && i < 6; i++) {           /* a pedal (not the wheel itself, X) */
            LONG d = g_pad.ax[i] - L.axBase[i];
            if (d > 350 || d < -350) { g_cfg.pad[L.capAct] = 200 + 2 * i + (d > 0); LEndCapture(); return; }
        }
        L.padBase &= (LONG)m; L.rawBase &= (LONG)r;              /* released buttons can be captured again */
        unsigned nm = m & ~(unsigned)L.padBase, nr = r & ~(unsigned)L.rawBase;
        for (int c = 1; c < 32; c++) if (nm & (1u << c)) { g_cfg.pad[L.capAct] = c; LEndCapture(); return; }
        for (int b = 0; b < 32; b++) if (nr & (1u << b)) { g_cfg.pad[L.capAct] = 101 + b; LEndCapture(); return; }
    }
}

static HWND LMake(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id) {
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h, L.wnd,
                             (HMENU)(INT_PTR)id, GetModuleHandleW(NULL), NULL);
    SendMessageW(c, WM_SETFONT, (WPARAM)L.font, TRUE);
    return c;
}

static void LBuildResolutions(void) {
    unsigned n = *G_MODE_COUNT;
    L.nres = 0;
    for (unsigned i = 0; i < n && i < 512; i++) {
        volatile int* e = G_MODE_TABLE + 4 * i;
        int w = e[0], h = e[1], fmt = e[3];
        if (w < 320 || h < 240 || fmt == 23 || fmt == 24 || fmt == 25) continue;   /* skip 16-bit modes */
        int k;
        for (k = 0; k < L.nres; k++) if (L.resW[k] == w && L.resH[k] == h) break;
        if (k < L.nres) { if (fmt == 22) L.resFmt[k] = 22; continue; }
        if (L.nres >= 64) break;
        L.resW[L.nres] = w; L.resH[L.nres] = h; L.resFmt[L.nres] = fmt; L.nres++;
    }
    if (!L.nres) {   /* no table: offer the desktop size */
        L.resW[0] = GetSystemMetrics(SM_CXSCREEN); L.resH[0] = GetSystemMetrics(SM_CYSCREEN); L.resFmt[0] = 22; L.nres = 1;
    }
    /* sort by width, then height */
    for (int i = 1; i < L.nres; i++)
        for (int j = i; j > 0 && (L.resW[j] < L.resW[j - 1] || (L.resW[j] == L.resW[j - 1] && L.resH[j] < L.resH[j - 1])); j--) {
            int t;
            t = L.resW[j]; L.resW[j] = L.resW[j - 1]; L.resW[j - 1] = t;
            t = L.resH[j]; L.resH[j] = L.resH[j - 1]; L.resH[j - 1] = t;
            t = L.resFmt[j]; L.resFmt[j] = L.resFmt[j - 1]; L.resFmt[j - 1] = t;
        }
}

static BOOL CALLBACK LMonEnum(HMONITOR hm, HDC dc, LPRECT rc, LPARAM lp) {
    (void)dc; (void)rc; (void)lp;
    MONITORINFOEXA mi; mi.cbSize = sizeof mi;
    if (L.nmon < 8 && GetMonitorInfoA(hm, (MONITORINFO*)&mi)) {
        int i = L.nmon++;
        if (mi.dwFlags & MONITORINFOF_PRIMARY && i) {     /* primary first */
            memmove(&L.monRc[1], &L.monRc[0], i * sizeof(RECT));
            memmove(&L.monName[1], &L.monName[0], i * sizeof L.monName[0]);
            i = 0;
        }
        L.monRc[i] = mi.rcMonitor; lstrcpynA(L.monName[i], mi.szDevice, 40);
    }
    return TRUE;
}

static void LBuildMonitors(void) {
    L.nmon = 0;
    EnumDisplayMonitors(NULL, NULL, LMonEnum, 0);
    if (!L.nmon) { SetRect(&L.monRc[0], 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)); L.monName[0][0] = 0; L.nmon = 1; }
}

static int LMonIndex(const char* name) {
    for (int i = 0; i < L.nmon; i++) if (name[0] && !lstrcmpiA(name, L.monName[i])) return i;
    return 0;
}

/* the monitor the game window goes on (also used by the window hook) */
/* the refresh rates the chosen monitor offers at its current size */
static void LFillRefresh(void) {
    SendMessageW(L.hz, CB_RESETCONTENT, 0, 0);
    SendMessageW(L.hz, CB_ADDSTRING, 0, (LPARAM)TR(L"Come Windows", L"As Windows"));
    L.nhz = 0;
    int mi = (int)SendMessageW(L.mon, CB_GETCURSEL, 0, 0);
    wchar_t dev[40]; MultiByteToWideChar(CP_ACP, 0, mi > 0 && mi < L.nmon ? L.monName[mi] : "", -1, dev, 40);
    DEVMODEW cur; memset(&cur, 0, sizeof cur); cur.dmSize = sizeof cur;
    if (!EnumDisplaySettingsW(dev[0] ? dev : NULL, ENUM_CURRENT_SETTINGS, &cur)) return;
    DEVMODEW dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
    for (DWORD i = 0; EnumDisplaySettingsW(dev[0] ? dev : NULL, i, &dm) && L.nhz < 24; i++) {
        if (dm.dmPelsWidth != cur.dmPelsWidth || dm.dmPelsHeight != cur.dmPelsHeight || dm.dmDisplayFrequency < 50) continue;
        int f = (int)dm.dmDisplayFrequency, k2 = 0;
        while (k2 < L.nhz && L.hzList[k2] != f) k2++;
        if (k2 < L.nhz) continue;
        int at = L.nhz; while (at > 0 && L.hzList[at - 1] > f) { L.hzList[at] = L.hzList[at - 1]; at--; }
        L.hzList[at] = f; L.nhz++;
    }
    int sel = 0;
    for (int k2 = 0; k2 < L.nhz; k2++) {
        wchar_t s[24]; wsprintfW(s, L"%d Hz", L.hzList[k2]); SendMessageW(L.hz, CB_ADDSTRING, 0, (LPARAM)s);
        if (L.hzList[k2] == g_natHz) sel = k2 + 1;
    }
    SendMessageW(L.hz, CB_SETCURSEL, sel, 0);
}

static RECT CfgMonitorRect(void) {
    if (!L.nmon) LBuildMonitors();
    return L.monRc[LMonIndex(g_cfg.monitor)];
}

/* Settings that belong to the screen (refresh, size, aspect) are kept per monitor model,
   in a [Monitor <model>] section: plugging in another monitor brings back what was chosen
   for it, or, for one never used, its own size and its highest refresh. */
static int MonModel(const char* dev, char* out, int n) {      /* "GSM5B7F" from MONITOR\GSM5B7F\{...}\0001 */
    DISPLAY_DEVICEA dd; memset(&dd, 0, sizeof dd); dd.cb = sizeof dd; out[0] = 0;
    char d[40]; lstrcpynA(d, dev, sizeof d);
    if (!d[0]) { MONITORINFOEXA mi; mi.cbSize = sizeof mi; POINT o = { 0, 0 };
                 if (!GetMonitorInfoA(MonitorFromPoint(o, MONITOR_DEFAULTTOPRIMARY), (MONITORINFO*)&mi)) return 0; lstrcpynA(d, mi.szDevice, sizeof d); }
    if (!EnumDisplayDevicesA(d, 0, &dd, 0)) return 0;
    char* p = strchr(dd.DeviceID, '\\'); char* q = p ? strchr(p + 1, '\\') : NULL;
    if (p && q && q - p - 1 > 0 && q - p - 1 < n) { memcpy(out, p + 1, q - p - 1); out[q - p - 1] = 0; }
    else lstrcpynA(out, dd.DeviceString, n);
    return out[0] != 0;
}
static int MonBestHz(const char* dev, int want) {             /* want if the monitor has it at its current size, else its highest */
    wchar_t w[40]; MultiByteToWideChar(CP_ACP, 0, dev, -1, w, 40);
    DEVMODEW cur; memset(&cur, 0, sizeof cur); cur.dmSize = sizeof cur;
    if (!EnumDisplaySettingsW(w[0] ? w : NULL, ENUM_CURRENT_SETTINGS, &cur)) return want;
    DEVMODEW dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm; int best = 0;
    for (DWORD i = 0; EnumDisplaySettingsW(w[0] ? w : NULL, i, &dm); i++) {
        if (dm.dmPelsWidth != cur.dmPelsWidth || dm.dmPelsHeight != cur.dmPelsHeight || dm.dmDisplayFrequency < 50) continue;
        if ((int)dm.dmDisplayFrequency == want) return want;
        if ((int)dm.dmDisplayFrequency > best) best = (int)dm.dmDisplayFrequency;
    }
    return best;
}
static void MonSection(char* sec, const char* model) { wsprintfA(sec, "Monitor%s %s", g_profile == 2 ? "2" : "", model); }
static const char* MonDev(int i) { if (!L.nmon) LBuildMonitors(); return i >= 0 && i < L.nmon ? L.monName[i] : ""; }
/* at start: the monitor the game goes on is not the one the settings were made on */
static void MonFollow(void) {
    char v[16], model[64], saved[64], sec[96]; const char* dev = MonDev(LMonIndex(g_cfg.monitor));
    wsprintfA(v, "Video%s", g_profile == 2 ? "2" : "");
    if (MonModel(dev, model, sizeof model)) {
        GetPrivateProfileStringA(v, "MonitorModel", "", saved, sizeof saved, g_ini);
        if (lstrcmpiA(saved, model)) {
            MonSection(sec, model);
            if (GetPrivateProfileIntA(sec, "Width", 0, g_ini) > 0) {          /* used before: what was chosen for it */
                g_cfg.width = GetPrivateProfileIntA(sec, "Width", g_cfg.width, g_ini);
                g_cfg.height = GetPrivateProfileIntA(sec, "Height", g_cfg.height, g_ini);
                g_cfg.aspect = GetPrivateProfileIntA(sec, "Aspect", 0, g_ini);
                if (g_cfg.aspect < 0 || g_cfg.aspect >= NASPECT) g_cfg.aspect = 0;
                g_natHz = GetPrivateProfileIntA(sec, "RefreshRate", 0, g_ini);
            } else if (saved[0]) {                                              /* a new one: its own size, its best refresh */
                RECT m = CfgMonitorRect(); g_cfg.width = m.right - m.left; g_cfg.height = m.bottom - m.top;
                g_cfg.aspect = 0; g_natHz = MonBestHz(dev, 0);
            }
            WritePrivateProfileStringA(v, "MonitorModel", model, g_ini);
        }
    }
    if (g_natHz > 0) g_natHz = MonBestHz(dev, g_natHz);                       /* (a refresh this monitor does not have: its best) */
}
static void MonSave(void) {
    char v[16], model[64], sec[96]; const char* dev = MonDev(LMonIndex(g_cfg.monitor));
    if (!MonModel(dev, model, sizeof model)) return;
    wsprintfA(v, "Video%s", g_profile == 2 ? "2" : ""); MonSection(sec, model);
    WritePrivateProfileStringA(v, "MonitorModel", model, g_ini);
    char b[16];
    wsprintfA(b, "%d", g_cfg.width); WritePrivateProfileStringA(sec, "Width", b, g_ini);
    wsprintfA(b, "%d", g_cfg.height); WritePrivateProfileStringA(sec, "Height", b, g_ini);
    wsprintfA(b, "%d", g_cfg.aspect); WritePrivateProfileStringA(sec, "Aspect", b, g_ini);
    wsprintfA(b, "%d", g_natHz); WritePrivateProfileStringA(sec, "RefreshRate", b, g_ini);
    if (g_profile != 2) WritePrivateProfileStringA("Video", "RefreshRate", b, g_ini);
}
/* launcher: another monitor picked in the list */
static void LMonPicked(void) {
    int mi = (int)SendMessageW(L.mon, CB_GETCURSEL, 0, 0); const char* dev = MonDev(mi);
    char model[64], sec[96];
    if (MonModel(dev, model, sizeof model) && (MonSection(sec, model), GetPrivateProfileIntA(sec, "Width", 0, g_ini) > 0)) {
        int w = GetPrivateProfileIntA(sec, "Width", 0, g_ini), h = GetPrivateProfileIntA(sec, "Height", 0, g_ini), a = GetPrivateProfileIntA(sec, "Aspect", 0, g_ini);
        for (int i = 0; i < L.nres; i++) if (L.resW[i] == w && L.resH[i] == h) SendMessageW(L.res, CB_SETCURSEL, i, 0);
        if (a >= 0 && a < NASPECT) SendMessageW(L.aspect, CB_SETCURSEL, a, 0);
        int hz = GetPrivateProfileIntA(sec, "RefreshRate", 0, g_ini); g_natHz = hz > 0 ? MonBestHz(dev, hz) : 0;
    } else g_natHz = MonBestHz(dev, 0);
    LFillRefresh();
}

static void LFillPadDevices(void) {
    wchar_t s[128];
    int sel = 0, n = 0;
    SendMessageW(L.padDev, CB_RESETCONTENT, 0, 0);
    SendMessageW(L.padDev, CB_ADDSTRING, 0, (LPARAM)TR(L"Automatico (il primo trovato)", L"Automatic (first one found)"));
    SendMessageW(L.padDev, CB_SETITEMDATA, n++, 0);
    int anyX = 0;
    for (DWORD i = 0; i < 4; i++) {
        XSTATE st;
        int on = g_xget && g_xget(i, &st) == ERROR_SUCCESS;
        if (!on && g_cfg.padDev != (int)i + 1) continue;
        anyX |= on;
        wsprintfW(s, TR(L"Controller Xbox / XInput n.%u%s", L"Xbox / XInput controller #%u%s"), (unsigned)i + 1,
                  on ? L"" : TR(L" (non collegato)", L" (not connected)"));
        SendMessageW(L.padDev, CB_ADDSTRING, 0, (LPARAM)s);
        SendMessageW(L.padDev, CB_SETITEMDATA, n, i + 1);
        if (g_cfg.padDev == (int)i + 1) sel = n;
        n++;
    }
    UINT nj = joyGetNumDevs();
    for (UINT i = 0; i < nj && i < 16; i++) {
        JOYINFOEX ji; JOYCAPSW caps;
        ji.dwSize = sizeof ji; ji.dwFlags = JOY_RETURNALL;
        int on = joyGetPosEx(i, &ji) == JOYERR_NOERROR && joyGetDevCapsW(i, &caps, sizeof caps) == JOYERR_NOERROR;
        if (!on && g_cfg.padDev != 100 + (int)i) continue;
        if (on && anyX && JoyIsXInputTwin(caps.szPname) && g_cfg.padDev != 100 + (int)i) continue;
        if (on) { wchar_t fn[96]; JoyFriendlyName(&caps, fn, 96); wsprintfW(s, L"%s (n.%u)", fn, i + 1); }
        else wsprintfW(s, TR(L"Joypad n.%u (non collegato)", L"Gamepad #%u (not connected)"), i + 1);
        SendMessageW(L.padDev, CB_ADDSTRING, 0, (LPARAM)s);
        SendMessageW(L.padDev, CB_SETITEMDATA, n, 100 + i);
        if (g_cfg.padDev == 100 + (int)i) sel = n;
        n++;
    }
    SendMessageW(L.padDev, CB_SETCURSEL, sel, 0);
}

static void LReadPadDevice(void) {
    int i = (int)SendMessageW(L.padDev, CB_GETCURSEL, 0, 0);
    int dev = i >= 0 ? (int)SendMessageW(L.padDev, CB_GETITEMDATA, i, 0) : 0;
    g_cfg.padDev = dev;
    g_cfg.padDevName[0] = 0;
    if (dev >= 100) {
        JOYCAPSW caps;
        if (joyGetDevCapsW(dev - 100, &caps, sizeof caps) == JOYERR_NOERROR)
            WideCharToMultiByte(CP_UTF8, 0, caps.szPname, -1, g_cfg.padDevName, sizeof g_cfg.padDevName, NULL, NULL);
    }
}

static void LVideoInfo(void) {
    int disp = SendMessageW(L.bord, BM_GETCHECK, 0, 0) == BST_CHECKED ? 2
             : SendMessageW(L.win, BM_GETCHECK, 0, 0) == BST_CHECKED ? 1 : 0;
    int m = (int)SendMessageW(L.mon, CB_GETCURSEL, 0, 0); if (m < 0) m = 0;
    int r = (int)SendMessageW(L.res, CB_GETCURSEL, 0, 0);
    int a = (int)SendMessageW(L.aspect, CB_GETCURSEL, 0, 0); if (a < 0) a = 0;
    int w = r >= 0 && r < L.nres ? L.resW[r] : 0, h = r >= 0 && r < L.nres ? L.resH[r] : 0;
    if (disp == 2) { w = L.monRc[m].right - L.monRc[m].left; h = L.monRc[m].bottom - L.monRc[m].top; }
    EnableWindow(L.res, disp != 2);
    EnableWindow(L.mon, disp != 0);
    wchar_t s[200];
    if (disp == 0 && g_profile)
        lstrcpyW(s, TR(L"Con due copie sullo stesso PC usa \"Senza bordi\" o \"Finestra\".",
                       L"With two copies on the same PC use \"Borderless\" or \"Window\"."));
    else if (!kAspect[a] || !h) {
        if (disp == 2) wsprintfW(s, TR(L"Tutto il monitor: %d x %d.", L"Whole monitor: %d x %d."), w, h);
        else lstrcpyW(s, TR(L"Immagine a tutto schermo, formato corretto.", L"Full-screen picture, correct proportions."));
    } else {
        float sa = (float)w / h, ta = kAspect[a];
        const wchar_t* band = ta > sa + 0.01f ? TR(L"bande nere sopra e sotto", L"black bars top and bottom")
                            : ta < sa - 0.01f ? TR(L"bande nere ai lati", L"black bars at the sides")
                            : TR(L"nessuna banda nera", L"no black bars");
        if (disp == 2) wsprintfW(s, TR(L"Tutto il monitor (%d x %d), %s.", L"Whole monitor (%d x %d), %s."), w, h, band);
        else wsprintfW(s, TR(L"Formato %s su %d x %d: %s.", L"Aspect %s on %d x %d: %s."), kAspectName[a], w, h, band);
    }
    SetWindowTextW(L.vinfo, s);
}

static void LSetTitle(void) {
    wchar_t s[128];
    if (g_profile) wsprintfW(s, TR(L"Radikal Bikers – Configurazione – Copia %d (stesso PC)",
                                   L"Radikal Bikers – Setup – Copy %d (same PC)"), g_profile);
    else lstrcpyW(s, TR(L"Radikal Bikers – Configurazione", L"Radikal Bikers – Setup"));
    SetWindowTextW(L.wnd, s);
}

static void LLinkEnable(void);
/* the dead zone of the stick, or how far the pad must turn when it steers with the gyroscope */
static void LFillDz(void) {
    wchar_t s[16];
    L.dzGyro = g_cfg.steer == 5 ? 2 : g_cfg.steer == 2 || g_cfg.steer == 3;
    SetWindowTextW(L.dzLbl, L.dzGyro == 2 ? TR(L"Corsa usata:", L"Travel used:") : L.dzGyro ? TR(L"Angolo max:", L"Max angle:") : TR(L"Zona morta:", L"Dead zone:"));
    SendMessageW(L.dz, CB_RESETCONTENT, 0, 0);
    if (L.dzGyro == 2) {
        for (int i = 1; i <= 10; i++) { wsprintfW(s, L"%d%%", i * 10); SendMessageW(L.dz, CB_ADDSTRING, 0, (LPARAM)s); }
        SendMessageW(L.dz, CB_SETCURSEL, (g_cfg.whTravel + 5) / 10 - 1, 0);
    } else if (L.dzGyro) {
        for (int i = 0; i <= 9; i++) { wsprintfW(s, L"%d\x00B0", 15 + i * 5); SendMessageW(L.dz, CB_ADDSTRING, 0, (LPARAM)s); }
        int k = (g_cfg.gyAngle - 13) / 5; SendMessageW(L.dz, CB_SETCURSEL, k < 0 ? 0 : k > 9 ? 9 : k, 0);
    } else {
        for (int i = 0; i <= 8; i++) { wsprintfW(s, L"%d%%", i * 5); SendMessageW(L.dz, CB_ADDSTRING, 0, (LPARAM)s); }
        int k = (g_cfg.deadzone + 2) / 5; SendMessageW(L.dz, CB_SETCURSEL, k > 8 ? 8 : k, 0);
    }
}

static void LFillControls(void);
static void LReadControls(void);
static int g_lkItemsLocal;
static void LLinkItems(void);

/* same-PC link on/off changes which copy's settings are shown */
static void LUpdateProfile(void) {
    int on = SendMessageW(L.lkId, CB_GETCURSEL, 0, 0) > 0;
    int local = SendMessageW(L.lkMode, CB_GETCURSEL, 0, 0) == 1;
    int want = on && local ? LinkClaimLocal() : 0;
    if (!want) LinkReleaseLocal();
    if (want == g_profile) return;
    LReadControls(); CfgSaveProfile(); MonSave();
    g_profile = want;
    CfgLoadProfile(); MonFollow();
    LFillControls();
    LSetTitle();
}

static void LFillControls(void) {
    wchar_t s[64];
    int sel = -1, desk = -1;
    SendMessageW(L.res, CB_RESETCONTENT, 0, 0);
    for (int i = 0; i < L.nres; i++) {
        int g = L.resW[i], h = L.resH[i], a = g, b = h;
        while (b) { int t = a % b; a = b; b = t; }
        int rw = g / a, rh = h / a;
        if (rw == 8 && rh == 5) { rw = 16; rh = 10; }
        if (rw == 43 && rh == 18) { rw = 21; rh = 9; }
        if (rw == 64 && rh == 27) { rw = 21; rh = 9; }
        wsprintfW(s, L"%d x %d   (%d:%d)", g, h, rw, rh);
        SendMessageW(L.res, CB_ADDSTRING, 0, (LPARAM)s);
        if (g == g_cfg.width && h == g_cfg.height) sel = i;
        if (g == GetSystemMetrics(SM_CXSCREEN) && h == GetSystemMetrics(SM_CYSCREEN)) desk = i;
    }
    SendMessageW(L.res, CB_SETCURSEL, sel >= 0 ? sel : desk >= 0 ? desk : L.nres - 1, 0);
    SendMessageW(L.full, BM_SETCHECK, g_cfg.disp == 0 ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(L.win, BM_SETCHECK, g_cfg.disp == 1 ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(L.bord, BM_SETCHECK, g_cfg.disp == 2 ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(L.native, BM_SETCHECK, g_natOn ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(L.aa, CB_SETCURSEL, g_natMsaa >= 8 ? 3 : g_natMsaa >= 4 ? 2 : g_natMsaa >= 2 ? 1 : 0, 0);
    SendMessageW(L.vsync, BM_SETCHECK, g_natVsync ? BST_CHECKED : BST_UNCHECKED, 0);
    { int hi = (g_hudScale + 5) / 10 - 5; if (hi < 0) hi = 0; if (hi > 10) hi = 10; SendMessageW(L.hud, CB_SETCURSEL, hi, 0); }
    SendMessageW(L.hudScore, CB_SETCURSEL, g_hudScorePos, 0); SendMessageW(L.hudRev, CB_SETCURSEL, g_hudRevPos, 0);
    SendMessageW(L.hudRes, CB_SETCURSEL, g_hudResults, 0);
    SendMessageW(L.intRes, CB_SETCURSEL, g_natScale >= 400 ? 4 : g_natScale >= 300 ? 3 : g_natScale >= 200 ? 2 : g_natScale >= 150 ? 1 : 0, 0);
    SendMessageW(L.sharp, CB_SETCURSEL, (g_natSharp + 5) / 10, 0);
    SendMessageW(L.freePlay, BM_SETCHECK, g_freePlay ? BST_CHECKED : BST_UNCHECKED, 0);
    LFillRefresh();
    SendMessageW(L.aspect, CB_SETCURSEL, g_cfg.aspect, 0);
    SendMessageW(L.mon, CB_RESETCONTENT, 0, 0);
    for (int i = 0; i < L.nmon; i++) {
        wsprintfW(s, L"%d: %d x %d%s", i + 1, L.monRc[i].right - L.monRc[i].left, L.monRc[i].bottom - L.monRc[i].top,
                  i == 0 ? TR(L" (principale)", L" (main)") : L"");
        SendMessageW(L.mon, CB_ADDSTRING, 0, (LPARAM)s);
    }
    SendMessageW(L.mon, CB_SETCURSEL, LMonIndex(g_cfg.monitor), 0);
    LFillPadDevices();
    LVideoInfo();
    SendMessageW(L.musVol, CB_SETCURSEL, g_cfg.musVol / 10, 0);
    SendMessageW(L.steer, CB_SETCURSEL, g_cfg.steer, 0);
    LFillDz();
    SendMessageW(L.lkMode, CB_SETCURSEL, g_cfg.linkUdp ? 0 : 1, 0);
    g_lkItemsLocal = -1; LLinkItems();
    SendMessageW(L.lkId, CB_SETCURSEL, !g_cfg.linkId ? 0 : !g_cfg.linkUdp ? 1 : g_cfg.linkId, 0);
    SetWindowTextA(L.lkPeer, g_cfg.linkPeer);
    char port[16]; wsprintfA(port, "%d", g_cfg.linkPort); SetWindowTextA(L.lkPort, port);
    LLinkEnable();
    LRefreshButtons();
}

static void LReadSteer(void) {
    int d = (int)SendMessageW(L.dz, CB_GETCURSEL, 0, 0), st = (int)SendMessageW(L.steer, CB_GETCURSEL, 0, 0);
    if (d >= 0) { if (L.dzGyro == 2) g_cfg.whTravel = 10 + d * 10; else if (L.dzGyro) g_cfg.gyAngle = 15 + d * 5; else g_cfg.deadzone = d * 5; }
    if (st >= 0) g_cfg.steer = st;
}

static void LReadControls(void) {
    int mv = (int)SendMessageW(L.musVol, CB_GETCURSEL, 0, 0);
    if (mv >= 0) g_cfg.musVol = mv * 10;
    int r = (int)SendMessageW(L.res, CB_GETCURSEL, 0, 0);
    if (r >= 0 && r < L.nres) { g_cfg.width = L.resW[r]; g_cfg.height = L.resH[r]; }
    g_cfg.disp = SendMessageW(L.bord, BM_GETCHECK, 0, 0) == BST_CHECKED ? 2
               : SendMessageW(L.win, BM_GETCHECK, 0, 0) == BST_CHECKED ? 1 : 0;
    g_cfg.windowed = g_cfg.disp != 0;
    g_natOn = SendMessageW(L.native, BM_GETCHECK, 0, 0) == BST_CHECKED;
    { int a2 = (int)SendMessageW(L.aa, CB_GETCURSEL, 0, 0); g_natMsaa = a2 == 3 ? 8 : a2 == 2 ? 4 : a2 == 1 ? 2 : 0; }
    g_natVsync = SendMessageW(L.vsync, BM_GETCHECK, 0, 0) == BST_CHECKED;
    { int h2 = (int)SendMessageW(L.hz, CB_GETCURSEL, 0, 0); g_natHz = h2 > 0 && h2 <= L.nhz ? L.hzList[h2 - 1] : 0; }
    PutInt("Video", "Antialiasing", g_natMsaa); PutInt("Video", "VSync", g_natVsync); PutInt("Video", "RefreshRate", g_natHz);
    { int hi = (int)SendMessageW(L.hud, CB_GETCURSEL, 0, 0); if (hi >= 0) g_hudScale = (hi + 5) * 10; PutInt("Video", "HudScale", g_hudScale); }
    { int q1 = (int)SendMessageW(L.hudScore, CB_GETCURSEL, 0, 0), q2 = (int)SendMessageW(L.hudRev, CB_GETCURSEL, 0, 0);
      g_hudScorePos = q1 > 0 ? q1 & 3 : 0; g_hudRevPos = q2 > 0 ? q2 & 3 : 0;
      PutInt("Video", "HudScorePos", g_hudScorePos); PutInt("Video", "HudRevPos", g_hudRevPos); }
    g_freePlay = SendMessageW(L.freePlay, BM_GETCHECK, 0, 0) == BST_CHECKED;
    g_hudResults = SendMessageW(L.hudRes, CB_GETCURSEL, 0, 0) == 1; PutInt("Video", "HudResults", g_hudResults);
    { static const int ks[5] = { 100, 150, 200, 300, 400 };
      int i2 = (int)SendMessageW(L.intRes, CB_GETCURSEL, 0, 0);
      g_natScale = ks[i2 > 0 && i2 < 5 ? i2 : 0];
      PutInt("Video", "InternalScale", g_natScale);
      int s2 = (int)SendMessageW(L.sharp, CB_GETCURSEL, 0, 0); if (s2 >= 0) g_natSharp = s2 * 10; PutInt("Video", "Sharpness", g_natSharp); }
    WritePrivateProfileStringA("Video", "Renderer", g_natOn ? "native" : "original", g_ini);
    int a = (int)SendMessageW(L.aspect, CB_GETCURSEL, 0, 0); g_cfg.aspect = a >= 0 && a < NASPECT ? a : 0;
    int mi = (int)SendMessageW(L.mon, CB_GETCURSEL, 0, 0);
    lstrcpynA(g_cfg.monitor, mi > 0 && mi < L.nmon ? L.monName[mi] : "", sizeof g_cfg.monitor);
    if (g_cfg.disp == 2) {                       /* borderless: the monitor's own size */
        RECT m = L.monRc[mi > 0 && mi < L.nmon ? mi : 0];
        g_cfg.width = m.right - m.left; g_cfg.height = m.bottom - m.top;
    }
    LReadPadDevice();
    LReadSteer();
    int id = (int)SendMessageW(L.lkId, CB_GETCURSEL, 0, 0);
    if (SendMessageW(L.lkMode, CB_GETCURSEL, 0, 0) == 1) g_cfg.linkId = id > 0 ? (g_cfg.linkId ? g_cfg.linkId : 1) : 0;
    else g_cfg.linkId = id >= 0 && id <= 2 ? id : 0;
    g_cfg.linkUdp = SendMessageW(L.lkMode, CB_GETCURSEL, 0, 0) != 1;
    char b[64];
    GetWindowTextA(L.lkPeer, b, sizeof b);
    char* p = b; while (*p == ' ') p++;
    char* e = p + lstrlenA(p); while (e > p && e[-1] == ' ') *--e = 0;
    lstrcpynA(g_cfg.linkPeer, p, sizeof g_cfg.linkPeer);
    GetWindowTextA(L.lkPort, b, sizeof b);
    int port = atoi(b); g_cfg.linkPort = port >= 1 && port <= 65535 ? port : 27500;
}

/* this PC's IPv4 addresses, to read out to the other player */
static void LLocalAddresses(char* out, int n) {
    WSADATA w; char host[256]; struct addrinfo hints = { 0 }, *res = NULL;
    out[0] = 0;
    if (WSAStartup(MAKEWORD(2, 2), &w)) return;
    hints.ai_family = AF_INET; hints.ai_socktype = SOCK_DGRAM;
    if (!gethostname(host, sizeof host) && !getaddrinfo(host, NULL, &hints, &res)) {
        for (struct addrinfo* a = res; a; a = a->ai_next) {
            const char* ip = inet_ntoa(((struct sockaddr_in*)a->ai_addr)->sin_addr);
            if (!strncmp(ip, "127.", 4) || strstr(out, ip)) continue;
            if (lstrlenA(out) + lstrlenA(ip) + 3 >= n) break;
            if (out[0]) lstrcatA(out, ", ");
            lstrcatA(out, ip);
        }
        freeaddrinfo(res);
    }
    WSACleanup();
}

/* "Cabinato" list: Spento / Cabinato 1 / Cabinato 2 for two PCs; on one PC the
   number is automatic, so just Spento / Attivo */
static int g_lkItemsLocal = -1;
static void LLinkItems(void) {
    int local = SendMessageW(L.lkMode, CB_GETCURSEL, 0, 0) == 1;
    if (local == g_lkItemsLocal) return;
    int sel = (int)SendMessageW(L.lkId, CB_GETCURSEL, 0, 0);
    int on = sel > 0;
    if (g_lkItemsLocal == 0 && sel > 0) g_cfg.linkId = sel;      /* remember 1 / 2 for the network */
    g_lkItemsLocal = local;
    SendMessageW(L.lkId, CB_RESETCONTENT, 0, 0);
    SendMessageW(L.lkId, CB_ADDSTRING, 0, (LPARAM)TR(L"Spento (gioco singolo)", L"Off (single player)"));
    if (local) SendMessageW(L.lkId, CB_ADDSTRING, 0, (LPARAM)TR(L"Attivo", L"On"));
    else {
        SendMessageW(L.lkId, CB_ADDSTRING, 0, (LPARAM)TR(L"Ospita la partita (Cabinato 1)", L"Host the game (Cabinet 1)"));
        SendMessageW(L.lkId, CB_ADDSTRING, 0, (LPARAM)TR(L"Unisciti a un host (Cabinato 2)", L"Join a host (Cabinet 2)"));
    }
    SendMessageW(L.lkId, CB_SETCURSEL, !on ? 0 : local ? 1 : (g_cfg.linkId == 2 ? 2 : 1), 0);
}

static void LLinkEnable(void) {
    LLinkItems();
    int sel = (int)SendMessageW(L.lkId, CB_GETCURSEL, 0, 0);
    int on = sel > 0;
    int net = SendMessageW(L.lkMode, CB_GETCURSEL, 0, 0) != 1;
    int join = on && net && sel == 2;             /* network: 1 = host, 2 = join */
    EnableWindow(L.lkMode, on);
    EnableWindow(L.lkPeer, join); EnableWindow(L.lkPeerLbl, join);
    EnableWindow(L.lkPort, on && net); EnableWindow(L.lkPortLbl, on && net);
    SetWindowTextW(L.lkPeerLbl, TR(L"Indirizzo dell'host:", L"Host address:"));
    wchar_t s[256];
    char port[16]; GetWindowTextA(L.lkPort, port, sizeof port);
    if (!on) lstrcpyW(s, TR(L"Spento: si gioca da soli.", L"Off: single player."));
    else if (!net && g_profile)
        wsprintfW(s, TR(L"Questa e' la copia %d (Cabinato %d). Avvia l'altra copia, anche dalla stessa cartella.",
                        L"This is copy %d (Cabinet %d). Start the other copy, even from the same folder."), g_profile, g_profile);
    else if (!net) lstrcpyW(s, TR(L"Avvia due copie (anche dalla stessa cartella): la prima e' il Cabinato 1, la seconda il 2.",
                                  L"Start two copies (even from the same folder): the first is Cabinet 1, the second 2."));
    else if (!join) {
        char ip[160]; LLocalAddresses(ip, sizeof ip);
        wsprintfW(s, TR(L"Sei l'host: dai a chi si unisce il tuo indirizzo (%S) e la porta %S.",
                        L"You are the host: give the other player your address (%S) and port %S."),
                  ip[0] ? ip : (g_lang ? "unknown" : "sconosciuto"), port);
    } else lstrcpyW(s, TR(L"Scrivi l'indirizzo dell'host (il suo launcher lo mostra) e la stessa porta.",
                          L"Enter the host's address (its launcher shows it) and the same port."));
    SetWindowTextW(L.lkInfo, s);
}

static LRESULT CALLBACK LProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_TIMER: {
        static wchar_t lastName[96];
        LONG lastConn = L.padShown;
        LPollCapture();
        if (g_pad.connected != lastConn || lstrcmpW(lastName, g_pad.name)) {
            wchar_t s[160];
            L.padShown = g_pad.connected; lstrcpyW(lastName, g_pad.name);
            if (g_pad.connected) wsprintfW(s, TR(L"Collegato: %s", L"Connected: %s"), g_pad.name);
            else lstrcpyW(s, TR(L"Non collegato", L"Not connected"));
            SetWindowTextW(L.padname, s);
        }
        static wchar_t lastHint[160];
        if (g_cfg.steer >= 2 && !L.capture) {            /* what the gyroscope says, live */
            wchar_t s[160];
            if (g_cfg.steer == 5) {
                int px = (int)g_pad.lx1000 / 10;
                if (!g_pad.connected) lstrcpyW(s, TR(L"Volante non trovato: collegalo e sceglilo alla voce Joypad.", L"No wheel: connect it and pick it as the gamepad."));
                else wsprintfW(s, TR(L"Volante: %d%%. Per i pedali clicca Accelera / Frena (colonna Joypad) e premili.",
                                     L"Wheel: %d%%. Pedals: click Accelerate / Brake (Gamepad column) and press them."), px);
            }
            else if (!g_gy.ok) lstrcpyW(s, TR(L"Giroscopio non trovato: serve un DualSense o un DualShock 4 (USB o Bluetooth).",
                                         L"No gyroscope: a DualSense or a DualShock 4 is needed (USB or Bluetooth)."));
            else wsprintfW(s, TR(L"Giroscopio: sterzo %d\x00B0, manubrio %d\x00B0. Inclina il joypad; alza il davanti per il manubrio su.",
                                 L"Gyroscope: steering %d\x00B0, bars %d\x00B0. Tilt the pad; lift its front for handlebars up."),
                           g_gy.roll / 10, g_gy.pitch / 10);
            if (lstrcmpW(s, lastHint)) { lstrcpyW(lastHint, s); SetWindowTextW(L.hint, s); }
        } else lastHint[0] = 0;
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(w);
        if (id >= ID_KEY0 && id < ID_KEY0 + NACT) { LStartCapture(1, id - ID_KEY0); return 0; }
        if (id >= ID_PAD0 && id < ID_PAD0 + NACT) { LStartCapture(2, id - ID_PAD0); return 0; }
        if (id == ID_DEFAULTS) {
            for (int i = 0; i < NACT; i++) { g_cfg.key[i] = kGameVk[i]; g_cfg.pad[i] = kDefPad[i]; }
            g_cfg.deadzone = 15; g_cfg.gyAngle = 35; g_cfg.gyUp = 22; g_cfg.whTravel = 40; LEndCapture(); LFillControls(); return 0;
        }
        if ((id == ID_LKID || id == ID_LKMODE) && HIWORD(w) == CBN_SELCHANGE) { LUpdateProfile(); LLinkEnable(); LVideoInfo(); return 0; }
        if ((id == ID_FULL || id == ID_WIN || id == ID_BORD) && HIWORD(w) == BN_CLICKED) { LVideoInfo(); return 0; }
        if (id == ID_MON && HIWORD(w) == CBN_SELCHANGE) LMonPicked();
        if ((id == ID_RES || id == ID_ASPECT || id == ID_MON) && HIWORD(w) == CBN_SELCHANGE) { LVideoInfo(); return 0; }
        if (id == ID_STEER && HIWORD(w) == CBN_SELCHANGE) { LReadSteer(); LFillDz(); if (!L.capture) LEndCapture(); return 0; }
        if (id == ID_PADDEV && HIWORD(w) == CBN_DROPDOWN) { LReadPadDevice(); LFillPadDevices(); return 0; }
        if (id == ID_PADDEV && HIWORD(w) == CBN_SELCHANGE) { LReadPadDevice(); return 0; }
        if (id == ID_EXTRACT) {
            if (L.capture) return 0;
            if (MessageBoxW(h, TR(L"Il gioco parte in una finestra, senza suoni, ed estrae la musica nella cartella \"musica\" "
                                  L"(ci vuole circa un minuto). Poi crea le colonne sonore intere e si chiude.\n\n"
                                  L"Se la cartella \"musica\" c'e' gia', viene conservata con il nome \"musica (vecchia N)\".\n\n"
                                  L"Continuare?",
                                  L"The game starts in a window, without sound, and extracts the music into the \"music\" folder "
                                  L"(it takes about a minute). Then it builds the whole soundtracks and closes.\n\n"
                                  L"If the music folder already exists, it is kept as \"music (old N)\".\n\n"
                                  L"Continue?"),
                            TR(L"Estrai musica", L"Extract music"), MB_YESNO | MB_ICONQUESTION) != IDYES) return 0;
            LReadControls();
            g_extractNow = 1;
            L.result = 1; DestroyWindow(h); return 0;
        }
        if (id == ID_TEXEXTRACT) {
            if (L.capture) return 0;
            if (MessageBoxW(h, TR(L"Il gioco parte in una finestra ed estrae le texture nella cartella \"texture\\estratte\" "
                                  L"(ci vuole meno di un minuto), poi si chiude. Non serve giocare.\n\n"
                                  L"Ogni immagine e' una porzione di 256 x 256 della memoria texture del gioco. "
                                  L"Ingrandiscile o ritoccale senza cambiare il nome e mettile in \"texture\\sostituzioni\".\n\n"
                                  L"Continuare?",
                                  L"The game starts in a window and extracts the textures into the \"textures\\dump\" folder "
                                  L"(it takes less than a minute), then closes. No need to play.\n\n"
                                  L"Each picture is a 256 x 256 part of the game's texture memory. "
                                  L"Enlarge or retouch them without renaming them and put them in \"textures\\replacements\".\n\n"
                                  L"Continue?"),
                            TR(L"Estrai texture", L"Extract textures"), MB_YESNO | MB_ICONQUESTION) != IDYES) return 0;
            LReadControls();
            g_texExtractNow = 1;
            L.result = 1; DestroyWindow(h); return 0;
        }
        if (id == ID_LANG && HIWORD(w) == CBN_SELCHANGE) {
            if (L.capture) LEndCapture();
            LReadControls();
            g_cfg.lang = (int)SendMessageW(L.lang, CB_GETCURSEL, 0, 0);
            LangApply();
            WritePrivateProfileStringA("Launcher", "Language", g_cfg.lang == 1 ? "it" : g_cfg.lang == 2 ? "en" : "auto", g_ini);
            L.result = 3; DestroyWindow(h); return 0;     /* RunLauncher builds it again in the new language */
        }
        if (id == ID_PLAY) {
            if (L.capture) return 0;
            LReadControls();
            /* host: no address, it learns the other PC from its first packet */
            if (g_cfg.linkId == 1 && g_cfg.linkUdp) g_cfg.linkPeer[0] = 0;
            if (g_cfg.linkId == 2 && g_cfg.linkUdp && !g_cfg.linkPeer[0]) {
                MessageBoxW(h, TR(L"Scrivi l'indirizzo dell'host (il suo launcher lo mostra come \"Sei l'host: ...\").",
                                  L"Enter the host's address (its launcher shows it as \"You are the host: ...\")."),
                            TR(L"Collegamento", L"Link"), MB_OK | MB_ICONWARNING);
                return 0;
            }
            if (g_cfg.linkId == 2 && g_cfg.linkUdp) {
                char ip[64], mine[200]; int port = g_cfg.linkPort;
                lstrcpynA(ip, g_cfg.linkPeer, sizeof ip);
                char* c = strchr(ip, ':'); if (c) { *c = 0; port = atoi(c + 1); }
                if (inet_addr(ip) == INADDR_NONE) {
                    MessageBoxW(h, TR(L"L'indirizzo dell'host non e' valido.\nScrivilo come 26.28.124.93 oppure 192.168.1.20",
                                      L"The host's address is not valid.\nWrite it like 26.28.124.93 or 192.168.1.20"),
                                TR(L"Collegamento", L"Link"), MB_OK | MB_ICONWARNING);
                    return 0;
                }
                /* this PC's own address + same port = talking to itself */
                LLocalAddresses(mine, sizeof mine);
                int self = !strncmp(ip, "127.", 4);
                for (char* p = mine; *p && !self; ) {
                    char* e = strstr(p, ", ");
                    int len = e ? (int)(e - p) : lstrlenA(p);
                    if (len == lstrlenA(ip) && !strncmp(p, ip, len)) self = 1;
                    p = e ? e + 2 : p + len;
                }
                if (self && port == g_cfg.linkPort) {
                    MessageBoxW(h, TR(L"Hai inserito l'indirizzo di QUESTO PC.\n"
                                      L"Serve l'indirizzo dell'host, cioe' del PC dell'altro giocatore.",
                                      L"You entered the address of THIS PC.\n"
                                      L"You need the host's address, that is the other player's PC."),
                                TR(L"Collegamento", L"Link"), MB_OK | MB_ICONWARNING);
                    return 0;
                }
            }
            L.result = 1; DestroyWindow(h); return 0;
        }
        if (id == ID_QUIT) { L.result = 2; DestroyWindow(h); return 0; }
        break;
    }
    case WM_CTLCOLORSTATIC:
        SetBkMode((HDC)w, TRANSPARENT);
        return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
    case WM_CLOSE:
        L.result = 2; DestroyWindow(h); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static int RunLauncher(void) {
    WNDCLASSW wc = { 0 };
    wc.lpfnWndProc = LProc; wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW); wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    wc.hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION); wc.lpszClassName = L"RBFixLauncher";
    RegisterClassW(&wc);

    HDC dc = GetDC(NULL); int dpi = GetDeviceCaps(dc, LOGPIXELSY); ReleaseDC(NULL, dc);
    L.font = CreateFontW(-MulDiv(9, dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    L.bold = CreateFontW(-MulDiv(9, dpi, 72), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    float k = dpi / 96.0f;
#define S(v) ((int)((v) * k + 0.5f))
    const int LK = 118;                     /* height of the link group */
    const int V = 278;                      /* extra height of the video group (+ music, texture, renderer, picture and HUD rows) */
    int W = S(560), rowH = S(27), top = S(204 + LK + V), H = top + NACT * rowH + S(118);
    RECT r = { 0, 0, W, H };
    DWORD st = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRectEx(&r, st, FALSE, 0);
    int ww = r.right - r.left, wh = r.bottom - r.top;
    L.result = 0; L.capture = 0; L.padShown = -1;
    L.wnd = CreateWindowExW(0, wc.lpszClassName, L"Radikal Bikers", st,
                            (GetSystemMetrics(SM_CXSCREEN) - ww) / 2, (GetSystemMetrics(SM_CYSCREEN) - wh) / 2,
                            ww, wh, NULL, NULL, wc.hInstance, NULL);

    HWND t;
    t = LMake(L"BUTTON", TR(L"Video e audio", L"Video and audio"), BS_GROUPBOX, S(12), S(8), S(536), S(84 + V), 0);  SendMessageW(t, WM_SETFONT, (WPARAM)L.bold, TRUE);
    LMake(L"STATIC", TR(L"Risoluzione:", L"Resolution:"), 0, S(26), S(34), S(90), S(20), 0);
    L.res  = LMake(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, S(120), S(30), S(220), S(300), ID_RES);
    LMake(L"STATIC", TR(L"Formato:", L"Aspect:"), 0, S(26), S(64), S(90), S(20), 0);
    L.aspect = LMake(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, S(120), S(60), S(220), S(300), ID_ASPECT);
    for (int i = 0; i < NASPECT; i++) SendMessageW(L.aspect, CB_ADDSTRING, 0, (LPARAM)kAspectName[i]);
    LMake(L"STATIC", L"Monitor:", 0, S(26), S(94), S(90), S(20), 0);
    L.mon  = LMake(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, S(120), S(90), S(220), S(300), ID_MON);
    L.full = LMake(L"BUTTON", TR(L"Schermo intero", L"Fullscreen"), BS_AUTORADIOBUTTON | WS_GROUP | WS_TABSTOP, S(360), S(30), S(180), S(22), ID_FULL);
    L.win  = LMake(L"BUTTON", TR(L"Finestra", L"Window"), BS_AUTORADIOBUTTON, S(360), S(60), S(180), S(22), ID_WIN);
    L.bord = LMake(L"BUTTON", TR(L"Senza bordi (tutto il monitor)", L"Borderless (whole monitor)"), BS_AUTORADIOBUTTON, S(360), S(90), S(185), S(22), ID_BORD);
    L.vinfo = LMake(L"STATIC", L"", 0, S(26), S(122), S(510), S(20), ID_VINFO);
    LMake(L"STATIC", TR(L"Volume musica:", L"Music volume:"), 0, S(26), S(154), S(92), S(20), 0);
    L.musVol = LMake(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, S(120), S(150), S(120), S(300), ID_MUSVOL);
    for (int i = 0; i <= 20; i++) {
        wchar_t v[16]; wsprintfW(v, i ? L"%d%%" : TR(L"Spenta", L"Off"), i * 10);
        SendMessageW(L.musVol, CB_ADDSTRING, 0, (LPARAM)v);
    }
    {
        char md[MAX_PATH], *q; GetModuleFileNameA(NULL, md, MAX_PATH);
        q = strrchr(md, '\\'); if (q) q[1] = 0; else md[0] = 0;
        int have = 0;
        static const char* const kIdx[4] = { "musica\\brani.txt", "musica\\tracks.txt", "music\\tracks.txt", "music\\brani.txt" };
        for (int v = 0; v < 4 && !have; v++) {
            char f[MAX_PATH]; wsprintfA(f, "%s%s", md, kIdx[v]);
            have = GetFileAttributesA(f) != INVALID_FILE_ATTRIBUTES;
        }
        LMake(L"BUTTON", have ? TR(L"Estrai di nuovo la musica...", L"Extract the music again...")
                              : TR(L"Estrai la musica dal gioco...", L"Extract the music from the game..."),
              BS_PUSHBUTTON | WS_TABSTOP, S(250), S(149), S(210), S(26), ID_EXTRACT);
        if (!have) LMake(L"STATIC", TR(L"(non ancora fatto)", L"(not done yet)"), 0, S(466), S(154), S(80), S(20), 0);
        /* textures: extracted already when either folder has pictures */
        int haveTex = 0;
        static const char* const kTex[2] = { "texture\\estratte\\*.png", "textures\\dump\\*.png" };
        for (int v = 0; v < 2 && !haveTex; v++) {
            char f[MAX_PATH]; WIN32_FIND_DATAA fd; HANDLE fh;
            wsprintfA(f, "%s%s", md, kTex[v]);
            if ((fh = FindFirstFileA(f, &fd)) != INVALID_HANDLE_VALUE) { haveTex = 1; FindClose(fh); }
        }
        LMake(L"STATIC", TR(L"Texture HD:", L"HD textures:"), 0, S(26), S(184), S(92), S(20), 0);
        LMake(L"BUTTON", haveTex ? TR(L"Estrai di nuovo le texture...", L"Extract the textures again...")
                                 : TR(L"Estrai le texture dal gioco...", L"Extract the textures from the game..."),
              BS_PUSHBUTTON | WS_TABSTOP, S(120), S(179), S(214), S(26), ID_TEXEXTRACT);
        L.native = LMake(L"BUTTON", TR(L"Renderer nativo Direct3D 11 (consigliato: pi\x00f9 fluido, texture HD senza cali)",
                                       L"Native Direct3D 11 renderer (recommended: smoother, HD textures without drops)"),
                         BS_AUTOCHECKBOX | WS_TABSTOP, S(26), S(212), S(510), S(22), ID_NATIVE);
        LMake(L"STATIC", L"Antialiasing:", 0, S(26), S(246), S(92), S(20), 0);
        L.aa = LMake(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, S(120), S(242), S(80), S(200), ID_AA);
        SendMessageW(L.aa, CB_ADDSTRING, 0, (LPARAM)TR(L"Spento", L"Off"));
        SendMessageW(L.aa, CB_ADDSTRING, 0, (LPARAM)L"2x"); SendMessageW(L.aa, CB_ADDSTRING, 0, (LPARAM)L"4x"); SendMessageW(L.aa, CB_ADDSTRING, 0, (LPARAM)L"8x");
        LMake(L"STATIC", TR(L"Frequenza:", L"Refresh:"), 0, S(214), S(246), S(70), S(20), 0);
        L.hz = LMake(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, S(286), S(242), S(120), S(300), ID_HZ);
        L.vsync = LMake(L"BUTTON", L"VSync", BS_AUTOCHECKBOX | WS_TABSTOP, S(416), S(244), S(130), S(22), ID_VSYNC);
        LMake(L"STATIC", TR(L"Scala HUD:", L"HUD size:"), 0, S(26), S(276), S(92), S(20), 0);
        L.hud = LMake(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, S(120), S(272), S(80), S(300), ID_HUD);
        for (int i = 5; i <= 15; i++) { wchar_t v2[16]; wsprintfW(v2, L"%d%%", i * 10); SendMessageW(L.hud, CB_ADDSTRING, 0, (LPARAM)v2); }
        LMake(L"STATIC", TR(L"Punteggi finali:", L"Final scores:"), 0, S(214), S(276), S(110), S(20), 0);
        L.hudRes = LMake(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, S(326), S(272), S(208), S(200), ID_HUDRES);
        SendMessageW(L.hudRes, CB_ADDSTRING, 0, (LPARAM)TR(L"Ai lati dello schermo", L"At the sides of the screen"));
        SendMessageW(L.hudRes, CB_ADDSTRING, 0, (LPARAM)TR(L"Originale, al centro", L"Original, in the middle"));
        LMake(L"STATIC", TR(L"Ris. interna:", L"Internal res.:"), 0, S(26), S(336), S(92), S(20), 0);
        L.intRes = LMake(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, S(120), S(332), S(150), S(200), ID_INTRES);
        SendMessageW(L.intRes, CB_ADDSTRING, 0, (LPARAM)TR(L"Come lo schermo", L"As the screen"));
        SendMessageW(L.intRes, CB_ADDSTRING, 0, (LPARAM)L"1.5x");
        SendMessageW(L.intRes, CB_ADDSTRING, 0, (LPARAM)TR(L"2x (1080p: 4K)", L"2x (1080p: 4K)"));
        SendMessageW(L.intRes, CB_ADDSTRING, 0, (LPARAM)L"3x (1080p: 6K)"); SendMessageW(L.intRes, CB_ADDSTRING, 0, (LPARAM)L"4x (1080p: 8K)");
        LMake(L"STATIC", TR(L"Nitidezza:", L"Sharpness:"), 0, S(346), S(184), S(66), S(20), 0);
        L.sharp = LMake(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, S(414), S(180), S(120), S(300), ID_SHARP);
        for (int i = 0; i <= 10; i++) { wchar_t v2[24]; wsprintfW(v2, i ? L"%d%%" : TR(L"Spenta", L"Off"), i * 10); SendMessageW(L.sharp, CB_ADDSTRING, 0, (LPARAM)v2); }
        LMake(L"STATIC", TR(L"Punteggio:", L"Score:"), 0, S(26), S(306), S(92), S(20), 0);
        L.hudScore = LMake(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, S(120), S(302), S(150), S(200), ID_HUDSCORE);
        LMake(L"STATIC", TR(L"Contagiri:", L"Rev counter:"), 0, S(286), S(306), S(80), S(20), 0);
        L.hudRev = LMake(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, S(370), S(302), S(164), S(200), ID_HUDREV);
        for (int q = 0; q < 2; q++) {
            HWND cb = q ? L.hudRev : L.hudScore;
            SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)TR(L"Originale", L"Original"));
            SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)TR(L"Angolo schermo, alto", L"Screen corner, top"));
            SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)TR(L"Angolo schermo, basso", L"Screen corner, bottom"));
            SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)TR(L"In basso", L"Bottom"));
        }
    }

    t = LMake(L"BUTTON", TR(L"Collegamento tra due cabinati (gioco in rete)", L"Link between two cabinets (two-player)"), BS_GROUPBOX, S(12), S(100 + V), S(536), S(LK - 8), 0);
    SendMessageW(t, WM_SETFONT, (WPARAM)L.bold, TRUE);
    LMake(L"STATIC", TR(L"Cabinato:", L"Cabinet:"), 0, S(26), S(126 + V), S(90), S(20), 0);
    L.lkId = LMake(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, S(120), S(122 + V), S(220), S(200), ID_LKID);
    L.lkMode = LMake(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, S(360), S(122 + V), S(174), S(200), ID_LKMODE);
    SendMessageW(L.lkMode, CB_ADDSTRING, 0, (LPARAM)TR(L"Altro PC in rete", L"Other PC (network)"));
    SendMessageW(L.lkMode, CB_ADDSTRING, 0, (LPARAM)TR(L"Stesso PC (2 copie)", L"Same PC (2 copies)"));
    L.lkPeerLbl = LMake(L"STATIC", TR(L"Indirizzo altro PC:", L"Other PC address:"), 0, S(26), S(156 + V), S(120), S(20), 0);
    L.lkPeer = LMake(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP, S(150), S(153 + V), S(190), S(24), ID_LKPEER);
    L.lkPortLbl = LMake(L"STATIC", TR(L"Porta UDP:", L"UDP port:"), 0, S(360), S(156 + V), S(70), S(20), 0);
    L.lkPort = LMake(L"EDIT", L"", WS_BORDER | ES_NUMBER | WS_TABSTOP, S(434), S(153 + V), S(100), S(24), ID_LKPORT);
    SendMessageW(L.lkPeer, EM_SETLIMITTEXT, 60, 0); SendMessageW(L.lkPort, EM_SETLIMITTEXT, 5, 0);
    L.lkInfo = LMake(L"STATIC", L"", 0, S(26), S(186 + V), S(510), S(20), ID_LKINFO);

    t = LMake(L"BUTTON", TR(L"Controlli", L"Controls"), BS_GROUPBOX, S(12), S(100 + LK + V), S(536), top - S(100 + LK + V) + NACT * rowH + S(40), 0);
    SendMessageW(t, WM_SETFONT, (WPARAM)L.bold, TRUE);
    LMake(L"STATIC", TR(L"Sterzo:", L"Steering:"), 0, S(26), S(126 + LK + V), S(90), S(20), 0);
    L.steer = LMake(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, S(120), S(122 + LK + V), S(220), S(200), ID_STEER);
    SendMessageW(L.steer, CB_ADDSTRING, 0, (LPARAM)TR(L"Tastiera / joypad (analogico)", L"Keyboard / gamepad (analog)"));
    SendMessageW(L.steer, CB_ADDSTRING, 0, (LPARAM)L"Mouse");
    SendMessageW(L.steer, CB_ADDSTRING, 0, (LPARAM)TR(L"Giroscopio: sterzo e manubrio su", L"Gyroscope: steering + bars up"));
    SendMessageW(L.steer, CB_ADDSTRING, 0, (LPARAM)TR(L"Giroscopio: solo sterzo", L"Gyroscope: steering only"));
    SendMessageW(L.steer, CB_ADDSTRING, 0, (LPARAM)TR(L"Giroscopio: solo manubrio su", L"Gyroscope: bars up only"));
    SendMessageW(L.steer, CB_ADDSTRING, 0, (LPARAM)TR(L"Volante da guida", L"Steering wheel"));
    L.dzLbl = LMake(L"STATIC", TR(L"Zona morta:", L"Dead zone:"), 0, S(360), S(126 + LK + V), S(80), S(20), 0);
    L.dz = LMake(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, S(444), S(122 + LK + V), S(90), S(250), ID_DZ);
    LMake(L"STATIC", TR(L"Joypad:", L"Gamepad:"), 0, S(26), S(160 + LK + V), S(90), S(20), 0);
    L.padDev = LMake(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, S(120), S(156 + LK + V), S(220), S(300), ID_PADDEV);
    L.padname = LMake(L"STATIC", L"", SS_ENDELLIPSIS | SS_NOPREFIX, S(360), S(160 + LK + V), S(176), S(20), ID_PADNAME);

    t = LMake(L"STATIC", TR(L"Azione", L"Action"), 0, S(26), top - S(22), S(150), S(20), 0);             SendMessageW(t, WM_SETFONT, (WPARAM)L.bold, TRUE);
    t = LMake(L"STATIC", TR(L"Tastiera", L"Keyboard"), 0, S(180), top - S(22), S(170), S(20), 0);          SendMessageW(t, WM_SETFONT, (WPARAM)L.bold, TRUE);
    t = LMake(L"STATIC", TR(L"Joypad", L"Gamepad"), 0, S(360), top - S(22), S(170), S(20), 0);            SendMessageW(t, WM_SETFONT, (WPARAM)L.bold, TRUE);
    for (int a = 0; a < NACT; a++) {
        int y = top + a * rowH;
        LMake(L"STATIC", kActName[a], 0, S(26), y + S(5), S(150), S(20), 0);
        L.keyBtn[a] = LMake(L"BUTTON", L"", BS_PUSHBUTTON | WS_TABSTOP, S(180), y, S(170), S(26), ID_KEY0 + a);
        L.padBtn[a] = LMake(L"BUTTON", L"", BS_PUSHBUTTON | WS_TABSTOP, S(360), y, S(174), S(26), ID_PAD0 + a);
    }
    int by = top + NACT * rowH + S(8);
    L.hint = LMake(L"STATIC", L"", 0, S(26), by, S(510), S(20), ID_HINT);
    int bb = H - S(44);
    L.freePlay = LMake(L"BUTTON", TR(L"Free play (si gioca senza gettoni: basta Start)", L"Free play (no coins: just press Start)"),
                       BS_AUTOCHECKBOX | WS_TABSTOP, S(26), bb - S(27), S(500), S(22), ID_FREEPLAY);
    LMake(L"BUTTON", TR(L"Ripristina predefiniti", L"Restore defaults"), BS_PUSHBUTTON | WS_TABSTOP, S(12), bb, S(150), S(32), ID_DEFAULTS);
    L.lang = LMake(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, S(172), bb + S(5), S(136), S(200), ID_LANG);
    SendMessageW(L.lang, CB_ADDSTRING, 0, (LPARAM)TR(L"Lingua: automatica", L"Language: automatic"));
    SendMessageW(L.lang, CB_ADDSTRING, 0, (LPARAM)L"Italiano");
    SendMessageW(L.lang, CB_ADDSTRING, 0, (LPARAM)L"English");
    SendMessageW(L.lang, CB_SETCURSEL, g_cfg.lang, 0);
    LMake(L"BUTTON", TR(L"Esci", L"Quit"), BS_PUSHBUTTON | WS_TABSTOP, S(318), bb, S(110), S(32), ID_QUIT);
    t = LMake(L"BUTTON", TR(L"Gioca", L"Play"), BS_PUSHBUTTON | WS_TABSTOP, S(438), bb, S(110), S(32), ID_PLAY);
    SendMessageW(t, WM_SETFONT, (WPARAM)L.bold, TRUE);
#undef S

    LBuildResolutions();
    LBuildMonitors();
    LSetTitle();
    LFillControls();
    LEndCapture();
    SetTimer(L.wnd, 1, 25, NULL);
    ShowWindow(L.wnd, SW_SHOW);
    SetForegroundWindow(L.wnd);

    MSG msg;
    while (!L.result && GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && !L.capture && msg.wParam == VK_RETURN) { SendMessageW(L.wnd, WM_COMMAND, ID_PLAY, 0); continue; }
        if (msg.message == WM_KEYDOWN && !L.capture && msg.wParam == VK_ESCAPE) { SendMessageW(L.wnd, WM_COMMAND, ID_QUIT, 0); continue; }
        if (L.capture && (msg.message == WM_KEYDOWN || msg.message == WM_KEYUP || msg.message == WM_SYSKEYDOWN ||
                          msg.message == WM_SYSKEYUP || msg.message == WM_CHAR || msg.message == WM_SYSCHAR)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    DeleteObject(L.font); DeleteObject(L.bold);
    return L.result;
}

/* Apply the chosen settings exactly where the old dialog stored them. */
typedef HWND (WINAPI *CWEA_t)(DWORD, LPCSTR, LPCSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
static CWEA_t g_realCWEA;
#define IAT_CREATEWINDOWEXA 0x0047C158

/* the game's own window: on the chosen monitor; borderless = covers it */
static HWND WINAPI HookCreateWindowExA(DWORD ex, LPCSTR cls, LPCSTR name, DWORD style, int x, int y, int w, int h,
                                       HWND parent, HMENU menu, HINSTANCE inst, LPVOID param) {
    if (!parent && (g_cfg.disp != 0 || g_natOn)) {
        RECT m = CfgMonitorRect();
        int mw = m.right - m.left, mh = m.bottom - m.top;
        if (g_cfg.disp == 2 || (g_cfg.disp == 0 && g_natOn)) {   /* (fullscreen with the native renderer: the picture is stretched to it) */
            style = WS_POPUP | (style & WS_VISIBLE);
            ex &= ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_DLGMODALFRAME);
            x = m.left; y = m.top; w = mw; h = mh;
        } else {
            x = m.left + (mw - w) / 2; y = m.top + (mh - h) / 2;
            if (y < m.top) y = m.top;
            if (x < m.left) x = m.left;
        }
    }
    HWND r = g_realCWEA(ex, cls, name, style, x, y, w, h, parent, menu, inst, param);
    if (!parent && !g_gameWnd) g_gameWnd = r;
    return r;
}

static void ApplySettings(void) {
    if (g_natOn && g_natHz > 0 && g_cfg.disp != 1) {   /* the chosen refresh (Windows puts it back when the game ends) */
        wchar_t dev[40]; MultiByteToWideChar(CP_ACP, 0, g_cfg.monitor, -1, dev, 40);
        DEVMODEW dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
        if (EnumDisplaySettingsW(dev[0] ? dev : NULL, ENUM_CURRENT_SETTINGS, &dm) && (int)dm.dmDisplayFrequency != g_natHz) {
            dm.dmDisplayFrequency = (DWORD)g_natHz; dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
            ChangeDisplaySettingsExW(dev[0] ? dev : NULL, &dm, NULL, CDS_FULLSCREEN, NULL);
        }
    }
    g_aspect = kAspect[g_cfg.aspect];
    g_musGain = g_cfg.musVol * 410 / 100;          /* external music volume chosen in the launcher (100 % = 1.6x, see MusInit) */
    *G_STEER_MODE = g_cfg.steer == 1;
    *G_WINDOWED = g_cfg.windowed || g_natOn ? 1 : 0;      /* native renderer: always a window (fullscreen = borderless) */
    *G_FULLSCREEN = g_cfg.windowed || g_natOn ? 0 : 1;
    int gw = g_cfg.width, gh = g_cfg.height;
    if (g_natOn && g_cfg.disp == 0) {                   /* native fullscreen: the monitor's own resolution, nothing stretched */
        RECT m = CfgMonitorRect(); gw = m.right - m.left; gh = m.bottom - m.top;
    }
    *GAME_WIDTH = gw;  *GAME_HEIGHT = gh;
    *G_SEL_W = gw;     *G_SEL_H = gh;
    if (!g_cfg.windowed) {
        int fmt = 22;
        for (int i = 0; i < L.nres; i++) if (L.resW[i] == g_cfg.width && L.resH[i] == g_cfg.height) fmt = L.resFmt[i];
        *G_FS_FORMAT = fmt; *G_SEL_FMT = fmt;
    }
}

/* ---------------------------------------------------------------- 4 GB of memory
 * radikalb.exe is a 32-bit program without the "large address aware" mark: 2 GB
 * of addresses, and loading the enlarged textures takes nearly all of them.  The
 * mark has to be in the file before the program starts, so (only when the player
 * agrees) the exe is renamed, a copy with that single bit set takes its name, and
 * the game is started again.  [Launcher] Memory4GB: 1 = refused, 2 = refused with
 * enlarged textures in the folder. */
static int LaaWriteCopy(const WCHAR* exe, const WCHAR* tmp) {
    int ok = 0; DWORD n = 0, w = 0, size;
    unsigned char* b = NULL;
    HANDLE f = CreateFileW(exe, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    size = GetFileSize(f, NULL);
    if (size >= 4096 && size <= 8u << 20 && (b = (unsigned char*)malloc(size)) && ReadFile(f, b, size, &n, NULL) && n == size) {
        IMAGE_DOS_HEADER* dh = (IMAGE_DOS_HEADER*)b;
        if (dh->e_magic == IMAGE_DOS_SIGNATURE && dh->e_lfanew > 0 && (DWORD)dh->e_lfanew < size - sizeof(IMAGE_NT_HEADERS32)) {
            IMAGE_NT_HEADERS32* nh = (IMAGE_NT_HEADERS32*)(b + dh->e_lfanew);
            if (nh->Signature == IMAGE_NT_SIGNATURE && nh->FileHeader.Machine == IMAGE_FILE_MACHINE_I386
                && !(nh->FileHeader.Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE)
                && !nh->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_SECURITY].Size) {       /* signed: leave it alone */
                nh->FileHeader.Characteristics |= IMAGE_FILE_LARGE_ADDRESS_AWARE;
                ok = 1;
            }
        }
    }
    CloseHandle(f);
    if (ok) {
        ok = 0;
        f = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
        if (f != INVALID_HANDLE_VALUE) {
            ok = WriteFile(f, b, size, &w, NULL) && w == size && FlushFileBuffers(f);
            CloseHandle(f);
            if (!ok) DeleteFileW(tmp);
        }
    }
    free(b);
    return ok;
}

/* 1: patched, the new copy of the game is running, this one has to quit */
static int LaaOffer(int test) {
    unsigned char* base = (unsigned char*)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS32* nh = (IMAGE_NT_HEADERS32*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nh->FileHeader.Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE) return 0;
    if (GetEnvironmentVariableA("RB_LAADONE", NULL, 0)) return 0;          /* already tried: never in a loop */
    int tex = g_texRepN > 0, said = GetPrivateProfileIntA("Launcher", "Memory4GB", 0, g_ini);
    if (!test && (said >= 2 || (said == 1 && !tex))) return 0;
    if (!test && MessageBoxW(NULL,
            TR(L"Questo radikalb.exe può usare al massimo 2 GB di memoria: le texture HD ci stanno a malapena "
               L"e il gioco potrebbe chiudersi o mostrare le texture normali.\n\n"
               L"Vuoi attivare i 4 GB? Cambia un solo bit dell'eseguibile; l'originale resta nella cartella "
               L"con il nome radikalb_2gb.exe. Poi il gioco riparte da solo.\n\n"
               L"Senza texture HD puoi anche rispondere No.",
               L"This radikalb.exe can use 2 GB of memory at most: the HD textures barely fit, "
               L"and the game may close or show the normal textures.\n\n"
               L"Enable 4 GB? It changes a single bit of the executable; the original stays in the folder "
               L"as radikalb_2gb.exe. Then the game restarts by itself.\n\n"
               L"Without HD textures you can answer No."),
            L"Radikal Bikers", MB_YESNO | MB_ICONQUESTION | MB_SETFOREGROUND) != IDYES) {
        PutInt("Launcher", "Memory4GB", tex ? 2 : 1);
        return 0;
    }
    WCHAR exe[MAX_PATH], tmp[MAX_PATH + 16], bak[MAX_PATH + 32];
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    int ok = 0;
    if (n > 4 && n < MAX_PATH && !lstrcmpiW(exe + n - 4, L".exe")) {
        lstrcpyW(tmp, exe); lstrcatW(tmp, L".new");
        for (int i = 1; i < 50; i++) {                                   /* a free name for the original */
            WCHAR num[24] = L"_2gb.exe";
            if (i > 1) wsprintfW(num, L"_2gb (%d).exe", i);
            lstrcpyW(bak, exe); bak[n - 4] = 0; lstrcatW(bak, num);
            if (GetFileAttributesW(bak) == INVALID_FILE_ATTRIBUTES) break;
            bak[0] = 0;
        }
        if (bak[0] && LaaWriteCopy(exe, tmp)) {
            if (!MoveFileW(exe, bak)) DeleteFileW(tmp);
            else if (MoveFileW(tmp, exe)) ok = 1;
            else { MoveFileW(bak, exe); DeleteFileW(tmp); }
        }
    }
    if (!ok) {
        if (!test) MessageBoxW(NULL,
            TR(L"Non è stato possibile cambiare l'eseguibile: controlla di poter scrivere nella cartella del gioco. "
               L"Il gioco parte com'era.",
               L"The executable could not be changed: check that the game folder is writable. The game starts as it was."),
            L"Radikal Bikers", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
        return 0;
    }
    STARTUPINFOW si; PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si); si.cb = sizeof si;
    SetEnvironmentVariableA("RB_LAADONE", "1");
    if (!CreateProcessW(exe, GetCommandLineW(), NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        MoveFileW(exe, tmp);                                             /* it does not start: the original back */
        if (MoveFileW(bak, exe)) DeleteFileW(tmp); else MoveFileW(tmp, exe);
        return 0;
    }
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return 1;
}

static INT_PTR WINAPI HookDialogBoxParamA(HINSTANCE inst, LPCSTR tmpl, HWND parent, DLGPROC proc, LPARAM lp) {
    (void)inst; (void)tmpl; (void)parent; (void)proc; (void)lp;
    char env[8];
    int play;
    {   /* 2 GB exe: offered before anything else (tests: RB_LAATEST=1 says yes) */
        int test = GetEnvironmentVariableA("RB_LAATEST", NULL, 0) != 0;
        if ((test || !GetEnvironmentVariableA("RB_AUTOSTART", NULL, 0)) && LaaOffer(test)) return 2;
    }
    /* two copies on this PC: each one has its own settings */
    if (g_cfg.linkId && !g_cfg.linkUdp) {
        g_profile = LinkClaimLocal();
        CfgLoadProfile();
    }
    MonFollow();                            /* another monitor than last time: its own settings */
    if (GetEnvironmentVariableA("RB_AUTOSTART", env, sizeof(env)) && env[0] == '1') {
        LBuildResolutions();
        play = 1;
        if (GetEnvironmentVariableA("RB_EXTRACTMUSIC", env, sizeof(env))) g_extractNow = 1;   /* test: as the launcher button */
        if (GetEnvironmentVariableA("RB_EXTRACTTEX", env, sizeof(env))) g_texExtractNow = 1;
    } else {
        do play = RunLauncher(); while (play == 3);        /* 3: language changed, build it again */
        play = play == 1;
    }
    if (!play) return 2;                    /* IDCANCEL: the game quits */
    CfgSave(); MonSave();
    if (g_texExtractNow) {                  /* this run only: small window, no link, texture extraction */
        int ow = g_cfg.width, oh = g_cfg.height, owin = g_cfg.windowed, od = g_cfg.disp, oa = g_cfg.aspect;
        g_cfg.width = 640; g_cfg.height = 480; g_cfg.windowed = 1; g_cfg.disp = 1; g_cfg.aspect = 0;
        ApplySettings();
        g_cfg.width = ow; g_cfg.height = oh; g_cfg.windowed = owin; g_cfg.disp = od; g_cfg.aspect = oa;
        if (!TexStartExtract()) {
            MessageBoxW(NULL, TR(L"Impossibile estrarre le texture: controlla di poter scrivere nella cartella del gioco.",
                                 L"Cannot extract the textures: check that the game folder is writable."),
                        L"Radikal Bikers", MB_OK | MB_ICONWARNING);
            return 2;
        }
        return 1;
    }
    if (g_extractNow) {                     /* this run only: small window, no link, extraction */
        int ow = g_cfg.width, oh = g_cfg.height, owin = g_cfg.windowed, od = g_cfg.disp, oa = g_cfg.aspect;
        g_cfg.width = 640; g_cfg.height = 480; g_cfg.windowed = 1; g_cfg.disp = 1; g_cfg.aspect = 0;
        ApplySettings();
        g_cfg.width = ow; g_cfg.height = oh; g_cfg.windowed = owin; g_cfg.disp = od; g_cfg.aspect = oa;
        if (!SxStartAuto()) {
            MessageBoxW(NULL, TR(L"Impossibile estrarre la musica: controlla di poter scrivere nella cartella del gioco "
                                 L"e che in radikalb_fix.ini ci sia [Audio] Stream=1.",
                                 L"Cannot extract the music: check that the game folder is writable "
                                 L"and that radikalb_fix.ini has [Audio] Stream=1."),
                        L"Radikal Bikers", MB_OK | MB_ICONWARNING);
            return 2;
        }
        return 1;
    }
    ApplySettings();
    InstallLink(g_ini);                     /* cabinet link as chosen in the launcher */
    return 1;                               /* IDOK */
}

/* ---------------------------------------------------------------- install */
static int PatchSlot(DWORD slot, void* expect, void* repl) {
    void** p = (void**)slot;
    if (*p != expect) return 0;
    DWORD old;
    VirtualProtect(p, 4, PAGE_READWRITE, &old); *p = repl; VirtualProtect(p, 4, old, &old);
    return 1;
}

static int PatchRel32(DWORD at, unsigned char op, DWORD oldTarget, void* newTarget) {
    unsigned char* c = (unsigned char*)at;
    if (c[0] != op || (DWORD)(at + 5 + *(int*)(c + 1)) != oldTarget) return 0;
    DWORD old;
    VirtualProtect(c, 5, PAGE_EXECUTE_READWRITE, &old);
    *(int*)(c + 1) = (int)((unsigned char*)newTarget - (c + 5));
    VirtualProtect(c, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), c, 5);
    return 1;
}

static void InstallInputAndLauncher(void) {
    HMODULE u = GetModuleHandleA("user32.dll");
    if (!u) return;
    /* only on the exact radikalb.exe we know */
    if (*(void**)IAT_GETASYNCKEYSTATE != (void*)GetProcAddress(u, "GetAsyncKeyState")) return;
    if (*(void**)IAT_DIALOGBOXPARAMA != (void*)GetProcAddress(u, "DialogBoxParamA")) return;
    if (((unsigned char*)INPUT_FUNC)[0] != 0xB0) return;     /* mov al, 0xff */

    CfgLoad();
    g_realGAKS = (GAKS_t)GetProcAddress(u, "GetAsyncKeyState");
    PatchSlot(IAT_GETASYNCKEYSTATE, (void*)g_realGAKS, (void*)HookGetAsyncKeyState);
    PatchSlot(IAT_DIALOGBOXPARAMA, (void*)GetProcAddress(u, "DialogBoxParamA"), (void*)HookDialogBoxParamA);
    g_realCWEA = (CWEA_t)GetProcAddress(u, "CreateWindowExA");
    PatchSlot(IAT_CREATEWINDOWEXA, (void*)g_realCWEA, (void*)HookCreateWindowExA);
    PatchRel32(INPUT_CALL_SITE, 0xE8, INPUT_FUNC, (void*)InputWrapper);
    PatchRel32(INPUT_JMP_SITE, 0xE9, INPUT_FUNC, (void*)InputWrapper);
    CreateThread(NULL, 0, PadThread, NULL, 0, NULL);
    CreateThread(NULL, 0, GyroThread, NULL, 0, NULL);
}
