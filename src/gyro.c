/*
 * The pad's motion sensors (DualSense, DualSense Edge, DualShock 4; XInput and winmm do not give them, so the HID
 * reports are read, never written). g_gy: roll > 0 the pad turned to the right like a handlebar, pitch > 0 its front
 * lifted, in tenths of a degree.
 *
 * "Up" in the pad's axes (x right, y out of its face, z towards the player) is turned by the gyroscope and pulled
 * slowly to the accelerometer: quick, and it never drifts. Roll is how far the pad's x axis is off the horizon (the
 * same however the pad is held); pitch is measured from the way the player holds it: the rest position follows the
 * pad, quickly off the race, slowly in it, and not at all while the front is up.
 */
static struct { volatile LONG on, ok, roll, pitch; volatile LONG vid, pid; } g_gy;   /* on: wanted; vid, pid: the pad in use (0: any) */
static float g_gyRest; static int g_gyRested;
static volatile LONG g_gyRace;                   /* racing: the rest position moves slowly */

static int GyroKnown(unsigned vid, unsigned pid) { return vid == 0x054C && (pid == 0x0CE6 || pid == 0x0DF2 || pid == 0x05C4 || pid == 0x09CC); }

/* where gyro x y z, accelerometer x y z are in this report (0: not such a report) */
static int GyroOffset(unsigned pid, const BYTE* r, DWORD n) {
    int ds4 = pid == 0x05C4 || pid == 0x09CC;
    if (r[0] == 0x01 && n >= 64) return ds4 ? 13 : 16;          /* USB */
    if (!ds4 && r[0] == 0x31 && n >= 78) return 17;             /* Bluetooth */
    if (ds4 && r[0] == 0x11 && n >= 78) return 15;
    return 0;
}

static HANDLE GyroOpen(unsigned* pidOut) {
    typedef void (__stdcall *GetGuid_t)(GUID*);
    typedef BOOLEAN (__stdcall *GetAttr_t)(HANDLE, void*);
    typedef BOOLEAN (__stdcall *GetFeat_t)(HANDLE, void*, ULONG);
    typedef HDEVINFO (__stdcall *ClassDevs_t)(const GUID*, PCWSTR, HWND, DWORD);
    typedef BOOL (__stdcall *EnumIf_t)(HDEVINFO, void*, const GUID*, DWORD, SP_DEVICE_INTERFACE_DATA*);
    typedef BOOL (__stdcall *IfDetail_t)(HDEVINFO, SP_DEVICE_INTERFACE_DATA*, SP_DEVICE_INTERFACE_DETAIL_DATA_W*, DWORD, DWORD*, void*);
    typedef BOOL (__stdcall *Destroy_t)(HDEVINFO);
    static HMODULE hid, sa;
    if (!hid) hid = LoadLibraryA("hid.dll");
    if (!sa) sa = LoadLibraryA("setupapi.dll");
    if (!hid || !sa) return INVALID_HANDLE_VALUE;
    GetGuid_t getGuid = (GetGuid_t)GetProcAddress(hid, "HidD_GetHidGuid");
    GetAttr_t getAttr = (GetAttr_t)GetProcAddress(hid, "HidD_GetAttributes");
    GetFeat_t getFeat = (GetFeat_t)GetProcAddress(hid, "HidD_GetFeature");
    ClassDevs_t classDevs = (ClassDevs_t)GetProcAddress(sa, "SetupDiGetClassDevsW");
    EnumIf_t enumIf = (EnumIf_t)GetProcAddress(sa, "SetupDiEnumDeviceInterfaces");
    IfDetail_t ifDetail = (IfDetail_t)GetProcAddress(sa, "SetupDiGetDeviceInterfaceDetailW");
    Destroy_t destroy = (Destroy_t)GetProcAddress(sa, "SetupDiDestroyDeviceInfoList");
    HANDLE best = INVALID_HANDLE_VALUE;
    if (!getGuid || !getAttr || !classDevs || !enumIf || !ifDetail || !destroy) return best;
    GUID g; getGuid(&g);
    HDEVINFO di = classDevs(&g, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (di == INVALID_HANDLE_VALUE) return best;
    for (int pass = 0; pass < 2 && best == INVALID_HANDLE_VALUE; pass++) {      /* the pad in use, else any */
        SP_DEVICE_INTERFACE_DATA ifd; ifd.cbSize = sizeof ifd;
        if (pass == 1 && g_gy.vid) break;               /* (a pad without sensors is in use: no other is taken) */
        for (DWORD k = 0; best == INVALID_HANDLE_VALUE && enumIf(di, NULL, &g, k, &ifd); k++) {
            union { SP_DEVICE_INTERFACE_DETAIL_DATA_W d; char raw[1024]; } det;
            det.d.cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
            if (!ifDetail(di, &ifd, &det.d, sizeof det, NULL, NULL)) continue;
            HANDLE h = CreateFileW(det.d.DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
            if (h == INVALID_HANDLE_VALUE) continue;
            struct { ULONG size; USHORT vid, pid, ver; } at = { sizeof at, 0, 0, 0 };
            int take = getAttr(h, &at) && GyroKnown(at.vid, at.pid) && (pass == 1 || (at.vid == g_gy.vid && at.pid == g_gy.pid));
            CloseHandle(h);
            if (!take) continue;
            h = CreateFileW(det.d.DevicePath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
            if (h == INVALID_HANDLE_VALUE) continue;
            if (getFeat) {                              /* over Bluetooth, asking for the calibration makes the pad send the full reports */
                BYTE f[64]; memset(f, 0, sizeof f); f[0] = at.pid == 0x05C4 || at.pid == 0x09CC ? 0x02 : 0x05;
                getFeat(h, f, f[0] == 0x02 ? 37 : 41);
            }
            best = h; *pidOut = at.pid;
        }
    }
    destroy(di);
    return best;
}

static void GyroFeed(const short s[6], float dt) {
    static float u[3]; static int have;
    float a[3] = { s[3] / 8192.0f, s[4] / 8192.0f, s[5] / 8192.0f }, w[3];
    float n = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    for (int i = 0; i < 3; i++) w[i] = s[i] / 16.384f * 0.0174533f;            /* rad/s */
    if (n < 0.1f) return;
    if (!have || dt > 0.2f) { for (int i = 0; i < 3; i++) u[i] = a[i] / n; have = 1; }
    else {
        float d[3] = { u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0] };   /* u x w */
        float k = n > 0.8f && n < 1.2f ? dt / 0.4f : dt / 4.0f;                 /* (being shaken: the gyroscope rules) */
        if (k > 1) k = 1;
        for (int i = 0; i < 3; i++) { u[i] += d[i] * dt; u[i] += k * (a[i] / n - u[i]); }
        float m = sqrtf(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
        if (m < 0.1f) { have = 0; return; }
        for (int i = 0; i < 3; i++) u[i] /= m;
    }
    float roll = asinf(fmaxf(-1, fminf(1, -u[0]))) * 57.29578f;
    float lie = sqrtf(u[1] * u[1] + u[2] * u[2]);
    if (lie > 0.35f) {                                  /* (nearly on its side the pitch means nothing) */
        float p = atan2f(-u[2], u[1]) * 57.29578f;
        if (!g_gyRested) { g_gyRest = p; g_gyRested = 1; }
        float e = p - g_gyRest; if (e > 180) e -= 360; if (e < -180) e += 360;
        if (!g_gyRace) g_gyRest += e * fminf(1, dt / 0.5f);
        else if (e < 8) g_gyRest += e * fminf(1, dt / (e < 0 ? 6.0f : 8.0f));
        if (g_gyRest > 180) g_gyRest -= 360;
        if (g_gyRest < -180) g_gyRest += 360;
        g_gy.pitch = (LONG)(e * 10);
    }
    g_gy.roll = (LONG)(roll * 10);
}

/* test (RB_GYROSIM="<from s>:<to s>:<roll deg>:<pitch deg>,..."): made-up sensors */
static int GyroSim(void) {
    static int init, n; static struct { float a, b, r, p; } ev[16]; static DWORD t0;
    if (!init) {
        char e[400]; init = 1; t0 = GetTickCount();
        if (GetEnvironmentVariableA("RB_GYROSIM", e, sizeof e)) for (char* c = e; c && *c && n < 16; ) {
            if (sscanf(c, "%f:%f:%f:%f", &ev[n].a, &ev[n].b, &ev[n].r, &ev[n].p) == 4) n++;
            c = strchr(c, ','); if (c) c++;
        }
    }
    if (!n) return 0;
    float t = (GetTickCount() - t0) / 1000.0f, r = 0, p = 0;
    for (int i = 0; i < n; i++) if (t >= ev[i].a && t < ev[i].b) { r = ev[i].r; p = ev[i].p; }
    g_gy.roll = (LONG)(r * 10); g_gy.pitch = (LONG)(p * 10); g_gy.ok = 1;
    return 1;
}

static DWORD WINAPI GyroThread(LPVOID unused) {
    (void)unused;
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL), h = INVALID_HANDLE_VALUE;
    unsigned pid = 0; LONG vid0 = 0, pid0 = 0;
    LARGE_INTEGER fq, last, now; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&last);
    for (;;) {
        if (g_gy.on && GyroSim()) { Sleep(4); continue; }
        if (h != INVALID_HANDLE_VALUE && (!g_gy.on || vid0 != g_gy.vid || pid0 != g_gy.pid)) { CloseHandle(h); h = INVALID_HANDLE_VALUE; }
        if (!g_gy.on) { g_gy.ok = 0; Sleep(50); continue; }
        if (h == INVALID_HANDLE_VALUE) {
            g_gy.ok = 0; g_gyRested = 0; vid0 = g_gy.vid; pid0 = g_gy.pid;
            h = GyroOpen(&pid);
            if (h == INVALID_HANDLE_VALUE) { Sleep(1000); continue; }
        }
        BYTE r[600]; DWORD got = 0; OVERLAPPED ov; memset(&ov, 0, sizeof ov); ov.hEvent = ev; ResetEvent(ev);
        int good = ReadFile(h, r, sizeof r, &got, &ov);
        if (!good && GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(ev, 500) == WAIT_OBJECT_0) good = GetOverlappedResult(h, &ov, &got, FALSE);
            else { CancelIo(h); GetOverlappedResult(h, &ov, &got, TRUE); }
        }
        int o = good ? GyroOffset(pid, r, got) : 0;
        if (!good) { CloseHandle(h); h = INVALID_HANDLE_VALUE; g_gy.ok = 0; Sleep(200); continue; }
        if (!o) { g_gy.ok = 0; continue; }
        short s[6]; memcpy(s, r + o, sizeof s);
        QueryPerformanceCounter(&now);
        GyroFeed(s, (float)(now.QuadPart - last.QuadPart) / (float)fq.QuadPart); last = now;
        g_gy.ok = 1;
    }
}
