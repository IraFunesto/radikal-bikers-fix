/*
 * In-game save-state menu (native renderer). Opened with the "Save-state menu" control
 * (F1 / right stick press by default, see the launcher). While it is open the game waits:
 * the last frame is drawn again with the menu over it. Up/down (d-pad, stick, arrows) to
 * choose, A / Enter to confirm, B / Esc or the menu control again to go back.
 * Included by dsound_proxy.c after input_launcher.c.
 */
#define SSM_W 760
#define SSM_H 580
#define SSM_ITEMS (SS_SLOTS * 2 + 2)      /* saves, loads, the PS1 models, back */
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
        int slot = i % SS_SLOTS, isSave = i < SS_SLOTS, isBack = i == SSM_ITEMS - 1, isMod = i == SSM_ITEMS - 2;
        if (i == SS_SLOTS || isMod) y += 14;
        RECT ir = { 24, y, w - 24, y + lh - 6 };
        if (i == sel) { HBRUSH hb = CreateSolidBrush(RGB(230, 190, 40)); FillRect(dc, &ir, hb); DeleteObject(hb); }
        int dim = isMod ? !PmAvailable() : !isSave && !isBack && !g_ssHave[slot];
        SetTextColor(dc, i == sel ? RGB(20, 20, 30) : dim ? RGB(110, 110, 125) : RGB(235, 235, 240));
        wchar_t t[96], d[64] = L"";
        if (isBack) lstrcpyW(t, g_lang ? L"Back to the game" : L"Torna al gioco");
        else if (isMod) lstrcpyW(t, g_lang ? L"PS1 riders and scooters..." : L"Piloti e scooter PS1...");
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

/* ---- the PS1 models menu: a row per arcade character and per player scooter, left/right
   to choose Arcade or one of the PS1 models; applied at once (seen when the game goes on) ---- */
#define PMM_W 980
#define PMM_H 800
#define PMM_ROWS (PM_CHOICES + 1)
static unsigned g_pmmPix[PMM_W * PMM_H];
static const wchar_t* PmmSlotName(int s) {
    static const wchar_t* it[] = { L"Nina", L"Sofia", L"Gino", L"Carlo", L"Scooter di Nina", L"Scooter di Sofia", L"Scooter di Gino", L"Scooter di Carlo" };
    static const wchar_t* en[] = { L"Nina", L"Sofia", L"Gino", L"Carlo", L"Nina's scooter", L"Sofia's scooter", L"Gino's scooter", L"Carlo's scooter" };
    return g_lang ? en[s] : it[s];
}
static void PmmValueName(int s, int v, wchar_t* out) {
    static const wchar_t* rit[] = { L"top verde", L"giacca blu", L"occhiali", L"muscoloso", L"giacca marrone", L"pelle nera", L"giacca rossa" };
    static const wchar_t* ren[] = { L"green top", L"blue jacket", L"glasses", L"muscles", L"brown jacket", L"black leather", L"red jacket" };
    static const wchar_t* sit[] = { L"verde", L"blu e giallo", L"rosso", L"giallo", L"rosso e arancio", L"blu", L"grigio" };
    static const wchar_t* sen[] = { L"green", L"blue and yellow", L"red", L"yellow", L"red and orange", L"blue", L"grey" };
    if (v <= 0) { lstrcpyW(out, L"Arcade"); return; }
    const wchar_t* d = v <= 7 ? (s < PM_RSLOTS ? (g_lang ? ren : rit) : (g_lang ? sen : sit))[v - 1] : L"";
    wsprintfW(out, L"PS1 %d  (%s)", v, d);
}
static void PmmDraw(HDC dc, int w, int h, int sel) {
    RECT r = { 0, 0, w, h };
    HBRUSH bg = CreateSolidBrush(RGB(18, 20, 32)); FillRect(dc, &r, bg); DeleteObject(bg);
    HBRUSH fr = CreateSolidBrush(RGB(230, 190, 40)); FrameRect(dc, &r, fr); RECT r2 = { 2, 2, w - 2, h - 2 }; FrameRect(dc, &r2, fr); DeleteObject(fr);
    SetBkMode(dc, TRANSPARENT);
    HFONT ft = SsmFont(40, 1), fi = SsmFont(29, 0), fs = SsmFont(21, 0);
    HGDIOBJ of = SelectObject(dc, ft);
    SetTextColor(dc, RGB(255, 210, 60));
    RECT tr = { 0, 16, w, 66 }; DrawTextW(dc, g_lang ? L"PS1 riders and scooters" : L"Piloti e scooter PS1", -1, &tr, DT_CENTER | DT_SINGLELINE);
    int y = 84, lh = 60;
    for (int i = 0; i < PMM_ROWS; i++) {
        int isBack = i == PMM_ROWS - 1;
        if (i == PM_RSLOTS || isBack) y += 14;
        RECT ir = { 24, y, w - 24, y + lh - 8 };
        if (i == sel) { HBRUSH hb = CreateSolidBrush(RGB(230, 190, 40)); FillRect(dc, &ir, hb); DeleteObject(hb); }
        SetTextColor(dc, i == sel ? RGB(20, 20, 30) : RGB(235, 235, 240));
        SelectObject(dc, fi);
        RECT lr = { ir.left + 18, ir.top, ir.right, ir.bottom };
        if (isBack) { DrawTextW(dc, g_lang ? L"Back to the game" : L"Torna al gioco", -1, &lr, DT_LEFT | DT_VCENTER | DT_SINGLELINE); y += lh; continue; }
        DrawTextW(dc, PmmSlotName(i), -1, &lr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        wchar_t v[64], t[80]; PmmValueName(i, g_pmWant[i], v); wsprintfW(t, L"\x25C0  %s  \x25B6", v);
        RECT vr = { ir.left, ir.top, ir.right - 18, ir.bottom }; DrawTextW(dc, t, -1, &vr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        y += lh;
    }
    SelectObject(dc, fs); SetTextColor(dc, RGB(150, 150, 165));
    RECT hr = { 24, h - 44, w - 24, h - 12 };
    DrawTextW(dc, g_pmMsg[0] ? g_pmMsg : (g_lang ? L"Left / right: choose.  Seen when you go back to the game (in a race: at the next biker select)." : L"Sinistra / destra: scegli.  Si vede tornando al gioco (in gara: alla prossima scelta del pilota)."), -1, &hr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(dc, of); DeleteObject(ft); DeleteObject(fi); DeleteObject(fs);
}
static void PmMenu(const unsigned* saved, unsigned n) {
    int sel = 0, open = 1, prev = SsmInput() | 16; DWORD holdT = 0;
    int maxv[PM_CHOICES]; for (int s = 0; s < PM_CHOICES; s++) maxv[s] = s < PM_RSLOTS ? (int)g_pmNR : (int)g_pmNS;
    g_pmMsg[0] = 0; g_pmMenuOpen = 1;
    PmmPaint: SsmPaint(g_pmmPix, PMM_W, PMM_H, PmmDraw, sel, 235); g_ovDirty = 1;
    while (open) {
        MSG m;
        while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageA(&m); }
        int b = SsmInput(), press = b & ~prev, moved = 0;
        if (prev & 16) { if (!b) prev = 0; else prev = b | 16; press = 0; }
        else {
            DWORD now = GetTickCount();
            if (b & 99) { if (press & 99) holdT = now + 400; else if (now >= holdT) { press |= b & 99; holdT = now + 150; } }
            prev = b;
        }
        if (press & 1) { sel = (sel + PMM_ROWS - 1) % PMM_ROWS; moved = 1; }
        if (press & 2) { sel = (sel + 1) % PMM_ROWS; moved = 1; }
        if ((press & 96) && sel < PMM_ROWS - 1) {
            int v = g_pmWant[sel] + ((press & 64) ? 1 : -1), mx = maxv[sel];
            if (v < 0) v = mx; if (v > mx) v = 0;
            g_pmMsg[0] = 0; PmChoose(sel, v); moved = 1;
        }
        if (press & 8) open = 0;
        else if ((press & 4) && sel == PMM_ROWS - 1) open = 0;
        if (moved) goto PmmPaint;
        g_ovPix = g_pmmPix; g_ovW = PMM_W; g_ovH = PMM_H; g_ovFrac = 0.86f; g_ovY = 0.0f;
        memcpy(POLY_LIST, saved, n * 4); *POLY_COUNT = n;
        if (!NatFrame()) break;
    }
    g_pmMenuOpen = 0;                       /* the choice is applied when the game goes on */
}

static void SsMenuFrame(void) {
    static unsigned saved[POLY_CAP];
    static wchar_t shown[64]; static DWORD shownT;
    /* a short message (state saved / loaded) at the top for 1.5 s */
    if (g_ssMsgT && GetTickCount() - g_ssMsgT < 1500) {
        if (shownT != g_ssMsgT) { shownT = g_ssMsgT; lstrcpynW(shown, g_ssMsg, 64); SsmPaint(g_sstPix, 640, 72, SsmDrawToast, 0, 230); g_ovDirty = 1; }
        g_ovPix = g_sstPix; g_ovW = 640; g_ovH = 72; g_ovFrac = 0.05f; g_ovY = 0.82f;
    } else if (g_ovPix == g_sstPix) g_ovPix = NULL;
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
            else if (sel == SSM_ITEMS - 2) { if (PmAvailable()) { PmMenu(saved, n); open = 0; } }
            else open = 0;
        }
        if (moved) { SsmPaint(g_ssmPix, SSM_W, SSM_H, SsmDrawMenu, sel, 235); g_ovDirty = 1; }
        if (!open) break;
        { static int tm = -1, it; if (tm < 0) tm = GetEnvironmentVariableA("RB_SSMENUTEST", NULL, 0) > 0; if (tm && ++it == 40) { sel = 4; SsmPaint(g_ssmPix, SSM_W, SSM_H, SsmDrawMenu, sel, 235); g_ovDirty = 1; } if (tm && it > 240) open = 0; }
        g_ovPix = g_ssmPix; g_ovW = SSM_W; g_ovH = SSM_H; g_ovFrac = 0.62f; g_ovY = 0.0f;
        memcpy(POLY_LIST, saved, n * 4); *POLY_COUNT = n;
        if (!NatFrame()) break;
    }
    g_ovPix = NULL;
    if (!loaded) { memcpy(POLY_LIST, saved, n * 4); *POLY_COUNT = n; }
    if (g_ssMsgT && GetTickCount() - g_ssMsgT < 1500) { shownT = 0; }   /* (the message is shown from the next frame) */
}
