/*
 * In-game save-state menu (native renderer). Opened with the "Save-state menu" control
 * (F1 / right stick press by default, see the launcher). While it is open the game waits:
 * the last frame is drawn again with the menu over it. Up/down (d-pad, stick, arrows) to
 * choose, A / Enter to confirm, B / Esc or the menu control again to go back.
 * Included by dsound_proxy.c after input_launcher.c.
 */
#define SSM_W 760
#define SSM_H 514
#define SSM_ITEMS (SS_SLOTS * 2 + 1)      /* saves, loads, back */
static unsigned g_ssmPix[SSM_W * SSM_H];
static unsigned g_sstPix[640 * 72];

/* a picture drawn with GDI on black, made into premultiplied BGRA with the given opacity */
static void SsmPaint(unsigned* dst, int w, int h, void (*draw)(HDC, int, int, int), int arg, int alpha) {
    BITMAPINFO bi; memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    void* bits = NULL; HDC dc = CreateCompatibleDC(NULL);
    HBITMAP bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!bm) { DeleteDC(dc); return; }
    HGDIOBJ old = SelectObject(dc, bm);
    draw(dc, w, h, arg);
    GdiFlush();
    const unsigned* s = (const unsigned*)bits;
    for (int i = 0; i < w * h; i++) {
        unsigned c = s[i];
        unsigned r = ((c >> 16) & 255) * alpha / 255, g = ((c >> 8) & 255) * alpha / 255, b = (c & 255) * alpha / 255;
        dst[i] = (unsigned)alpha << 24 | r << 16 | g << 8 | b;
    }
    SelectObject(dc, old); DeleteObject(bm); DeleteDC(dc);
}

static HFONT SsmFont(int px, int bold) {
    return CreateFontW(-px, 0, 0, 0, bold ? FW_BOLD : FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
}

static void SsmDrawMenu(HDC dc, int w, int h, int sel) {
    RECT r = { 0, 0, w, h };
    HBRUSH bg = CreateSolidBrush(RGB(18, 20, 32)); FillRect(dc, &r, bg); DeleteObject(bg);
    HBRUSH fr = CreateSolidBrush(RGB(230, 190, 40)); FrameRect(dc, &r, fr); RECT r2 = { 2, 2, w - 2, h - 2 }; FrameRect(dc, &r2, fr); DeleteObject(fr);
    SetBkMode(dc, TRANSPARENT);
    HFONT ft = SsmFont(40, 1), fi = SsmFont(29, 0), fs = SsmFont(22, 0);
    HGDIOBJ of = SelectObject(dc, ft);
    SetTextColor(dc, RGB(255, 210, 60));
    RECT tr = { 0, 18, w, 70 }; DrawTextW(dc, g_lang ? L"Save states" : L"Salvataggi", -1, &tr, DT_CENTER | DT_SINGLELINE);
    int y = 88, lh = 52;
    for (int i = 0; i < SSM_ITEMS; i++) {
        int slot = i % SS_SLOTS, isSave = i < SS_SLOTS, isBack = i == SSM_ITEMS - 1;
        if (i == SS_SLOTS || isBack) y += 14;
        RECT ir = { 24, y, w - 24, y + lh - 6 };
        if (i == sel) { HBRUSH hb = CreateSolidBrush(RGB(230, 190, 40)); FillRect(dc, &ir, hb); DeleteObject(hb); }
        int dim = !isSave && !isBack && !g_ssHave[slot];
        SetTextColor(dc, i == sel ? RGB(20, 20, 30) : dim ? RGB(110, 110, 125) : RGB(235, 235, 240));
        wchar_t t[96], d[64] = L"";
        if (isBack) lstrcpyW(t, g_lang ? L"Back to the game" : L"Torna al gioco");
        else {
            wsprintfW(t, isSave ? (g_lang ? L"Save to slot %d" : L"Salva nello slot %d") : (g_lang ? L"Load slot %d" : L"Carica lo slot %d"), slot + 1);
            if (g_ssHave[slot]) { SYSTEMTIME* st = &g_ssWhen[slot]; wsprintfW(d, L"%02d/%02d  %02d:%02d", st->wDay, st->wMonth, st->wHour, st->wMinute); }
            else lstrcpyW(d, g_lang ? L"empty" : L"vuoto");
        }
        SelectObject(dc, fi);
        RECT lr = { ir.left + 18, ir.top, ir.right, ir.bottom }; DrawTextW(dc, t, -1, &lr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        if (d[0]) { SelectObject(dc, fs); RECT dr = { ir.left, ir.top, ir.right - 18, ir.bottom }; DrawTextW(dc, d, -1, &dr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE); }
        y += lh;
    }
    SelectObject(dc, of); DeleteObject(ft); DeleteObject(fi); DeleteObject(fs);
}

static void SsmDrawToast(HDC dc, int w, int h, int unused) {
    (void)unused;
    RECT r = { 0, 0, w, h };
    HBRUSH bg = CreateSolidBrush(RGB(18, 20, 32)); FillRect(dc, &r, bg); DeleteObject(bg);
    HBRUSH fr = CreateSolidBrush(RGB(230, 190, 40)); FrameRect(dc, &r, fr); DeleteObject(fr);
    SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(255, 220, 80));
    HFONT f = SsmFont(34, 1); HGDIOBJ of = SelectObject(dc, f);
    DrawTextW(dc, g_ssMsg, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(dc, of); DeleteObject(f);
}

/* controls in the menu: bits 1 up, 2 down, 4 confirm, 8 back, 32 left, 64 right */
static int SsmInput(void) {
    int b = 0, focus = GameHasFocus();
    if (focus) {
        if (GetAsyncKeyState(VK_UP) & 0x8000) b |= 1;
        if (GetAsyncKeyState(VK_LEFT) & 0x8000) b |= 32;
        if (GetAsyncKeyState(VK_RIGHT) & 0x8000) b |= 64;
        if (GetAsyncKeyState(VK_DOWN) & 0x8000) b |= 2;
        if ((GetAsyncKeyState(VK_RETURN) & 0x8000) || (GetAsyncKeyState(VK_SPACE) & 0x8000)) b |= 4;
        if ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) || (GetAsyncKeyState(VK_BACK) & 0x8000)) b |= 8;
        if (g_cfg.key[A_MENU] && (GetAsyncKeyState(g_cfg.key[A_MENU]) & 0x8000)) b |= 8;
    }
    if (ScriptKey(VK_UP)) b |= 1;
    if (ScriptKey(VK_DOWN)) b |= 2;
    if (ScriptKey(VK_RETURN)) b |= 4;
    if (ScriptKey(VK_ESCAPE)) b |= 8;
    if (ScriptKey(VK_LEFT)) b |= 32;
    if (ScriptKey(VK_RIGHT)) b |= 64;
    if (g_pad.connected) {
        if (PadDown(P_DUP) || PadDown(P_SU)) b |= 1;
        if (PadDown(P_DLEFT) || PadDown(P_SL)) b |= 32;
        if (PadDown(P_DRIGHT) || PadDown(P_SR)) b |= 64;
        if (PadDown(P_DDOWN) || PadDown(P_SD)) b |= 2;
        if (PadDown(P_A)) b |= 4;
        if (PadDown(P_B) || PadDown(g_cfg.pad[A_MENU])) b |= 8;
    }
    return b;
}

/* the menu holds the game: both sound buffers stop where they are (they loop: what they last held was heard
   over and over) and go on from there. After loading a state what was queued is of another moment: silence. */
static void SsmSound(int stop, int loaded) {
    void** b[2] = { AUD_OK ? AUD_DSB : NULL, g_musBuf };
    if (g_musBuf) EnterCriticalSection(&g_musLock);
    for (int i = 0; i < 2; i++) {
        if (!b[i]) continue;
        if (stop) { ((long (__stdcall*)(void*))(*(void***)b[i])[18])(b[i]); continue; }
        if (loaded && i == 0) {
            void *p1 = NULL, *p2 = NULL; DWORD l1 = 0, l2 = 0;
            if (!((long (__stdcall*)(void*, DWORD, DWORD, void**, DWORD*, void**, DWORD*, DWORD))(*(void***)b[i])[11])
                    (b[i], 0, 0, &p1, &l1, &p2, &l2, 2 /* the entire buffer */)) {
                if (p1) memset(p1, 0, l1);
                if (p2) memset(p2, 0, l2);
                ((long (__stdcall*)(void*, void*, DWORD, void*, DWORD))(*(void***)b[i])[19])(b[i], p1, l1, p2, l2);
            }
        }
        g_musGameAudioTick = GetTickCount();
        ((long (__stdcall*)(void*, DWORD, DWORD, DWORD))(*(void***)b[i])[12])(b[i], 0, 0, 1 /* looping */);
    }
    if (g_musBuf) LeaveCriticalSection(&g_musLock);
}

static void SsMenuFrame(void) {
    static unsigned saved[POLY_CAP];
    static wchar_t shown[64]; static DWORD shownT;
    /* a short message (state saved / loaded) at the top for 1.5 s */
    if (g_ssMsgT && GetTickCount() - g_ssMsgT < 1500) {
        if (shownT != g_ssMsgT) { shownT = g_ssMsgT; lstrcpynW(shown, g_ssMsg, 64); SsmPaint(g_sstPix, 640, 72, SsmDrawToast, 0, 230); g_ovDirty = 1; }
        g_ovPix = g_sstPix; g_ovW = 640; g_ovH = 72; g_ovFrac = 0.05f; g_ovY = 0.82f;
    } else { if (g_ovPix == g_sstPix) g_ovPix = NULL; }
    if (!g_ssMenuReq) return;
    g_ssMenuReq = 0;
    /* (not while another cabinet is really linked: it would go on without us) */
    int linked = g_lkOn && g_lk && g_lk->alive[g_lkSide ^ 1] && GetTickCount() - (DWORD)g_lk->alive[g_lkSide ^ 1] < 3000;
    if (linked) { SsMessage(g_lang ? L"Not while linked to another cabinet" : L"Non disponibile in gioco collegato"); return; }
    if (!g_natOn || !g_natDev || g_natFailed) { SsMessage(g_lang ? L"Needs the native renderer" : L"Serve il renderer nativo"); return; }
    unsigned n = *POLY_COUNT; if (n > POLY_CAP) return;
    memcpy(saved, POLY_LIST, n * 4);
    int sel = 0, open = 1, prev = SsmInput() | 16, loaded = 0;            /* (keys still held from opening: wait for release) */
    DWORD holdT = 0;
    SsmPaint(g_ssmPix, SSM_W, SSM_H, SsmDrawMenu, sel, 235);
    g_ovDirty = 1;
    SsmSound(1, 0);
    while (open) {
        MSG m;
        while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageA(&m); }
        int b = SsmInput(), press = b & ~prev, moved = 0;
        if (prev & 16) { if (!b) prev = 0; else prev = b | 16; press = 0; }
        else {
            DWORD now = GetTickCount();
            if (b & 3) { if (press & 3) holdT = now + 400; else if (now >= holdT) { press |= b & 3; holdT = now + 120; } }
            prev = b;
        }
        if (press & 1) { sel = (sel + SSM_ITEMS - 1) % SSM_ITEMS; moved = 1; }
        if (press & 2) { sel = (sel + 1) % SSM_ITEMS; moved = 1; }
        if (press & 8) open = 0;
        else if (press & 4) {
            if (sel < SS_SLOTS) { SsSave(sel); open = 0; }
            else if (sel < SS_SLOTS * 2) { if (g_ssHave[sel - SS_SLOTS]) { SsLoad(sel - SS_SLOTS); loaded = 1; open = 0; } }
            else open = 0;
        }
        if (moved) { SsmPaint(g_ssmPix, SSM_W, SSM_H, SsmDrawMenu, sel, 235); g_ovDirty = 1; }
        if (!open) break;
        { static int tm = -1, it; if (tm < 0) tm = GetEnvironmentVariableA("RB_SSMENUTEST", NULL, 0) > 0; if (tm && ++it == 40) { sel = 4; SsmPaint(g_ssmPix, SSM_W, SSM_H, SsmDrawMenu, sel, 235); g_ovDirty = 1; } if (tm && it > 240) open = 0; }
        g_ovPix = g_ssmPix; g_ovW = SSM_W; g_ovH = SSM_H; g_ovFrac = 0.62f; g_ovY = 0.0f;
        memcpy(POLY_LIST, saved, n * 4); *POLY_COUNT = n;
        if (!NatFrame()) break;
    }
    SsmSound(0, loaded);
    g_ovPix = NULL;
    if (!loaded) { memcpy(POLY_LIST, saved, n * 4); *POLY_COUNT = n; }
    if (g_ssMsgT && GetTickCount() - g_ssMsgT < 1500) { shownT = 0; }   /* (the message is shown from the next frame) */
}
