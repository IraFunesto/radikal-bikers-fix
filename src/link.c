/*
 * Cabinet link (two Radikal Bikers machines racing each other).
 *
 * The arcade board has a Gaelco serial link chip (MAME: gaelco_serial_device):
 *   0x510103 read  = received byte          (data_r: also sets READY, drops IRQ6)
 *   0x510105 write = byte to send            (data_w: READY low for one byte time)
 *   0x510101 read  = status: bit0 READY, bit1 = the OTHER cabinet's RTS
 *   0x510103 write = latch bit 0: TR  (1 while this cabinet transmits)
 *   0x51010B write = latch bit 1: RTS (0 = idle / ready, 1 = busy sending)
 *   a received byte raises 68k IRQ 6 (vector -> 0x1908)
 * The PC emulator ignores all of it, and reads come straight from the 68k
 * memory array, so the DLL cannot see the status/data reads. Instead every
 *     btst #n,$510101.l      (75 sites)  and
 *     move.b $510103.l,dN    (21 sites)
 * in the ROM is redirected to a tiny routine that first writes a "magic"
 * I/O address (0x5101F1 / 0x5101F3, caught by our hook on the emulator's I/O
 * write handler) where the DLL refreshes the status byte / pops the next
 * received byte, then does the original read. The game code is otherwise
 * untouched, so its own protocol (sync, packets, retries) runs as on the
 * arcade.
 *
 * Received bytes go through a FIFO, so nothing is lost if the other side is a
 * bit ahead. Transport: shared memory between two copies of the game on the
 * same PC, or UDP for two PCs (reliable byte stream with sequence numbers).
 *
 * radikalb_fix.ini:
 *   [Link]
 *   Id=0          0 = no link (default), 1 or 2 = this cabinet's number
 *   Mode=local    local = other copy on this PC, udp = other PC
 *   Port=27500    udp: local port
 *   Peer=192.168.1.20:27500   udp: the other PC
 */
#include <winsock2.h>

#define LINK_CPU_CTX     0x065781E0u
#define LINK_SLICE_CALL  0x00408204u     /* call cpu_run(cycles, ctx) in the frame loop */
#define LINK_CPU_RUN     0x004019A0u
#define LINK_SET_IRQ     0x0045DF10u     /* Musashi m68k_set_irq(level) */
#define LINK_INT_LEVEL   (*(volatile unsigned*)0x064EC1E0u)   /* level << 8 */
#define LINK_IOW         0x00411A40u     /* I/O write handler (addr, data, size) */
#define LINK_IOW_RET     0x00411A4Au
#define LINK_CAVE        0x32500u        /* free ROM (0xFF filled) */
#define LINK_ID_RAM      0xFE431Cu       /* game's own "link" setting (0 off, 1, 2) */

#define RING_SIZE 65536
typedef struct { volatile LONG wr, rd; unsigned char b[RING_SIZE]; } LinkRing;
typedef struct {
    volatile LONG magic;
    volatile LONG alive[2];              /* tick of last poll, per cabinet */
    volatile LONG rts[2];                /* 1 = RTS bit set (cabinet idle) */
    volatile LONG tokens[2];             /* frame sync tokens sent by cabinet i */
    LinkRing ring[2];                    /* ring[i]: bytes TO cabinet i */
    volatile LONG mod[2][8];             /* PS1 models mod: each cabinet's choices (ps1mod.c) */
} LinkShared;

static LinkShared* g_lk;                 /* shared (local) or private (udp) */
static int  g_lkId, g_lkSide, g_lkUdp, g_lkOn;
static int  g_lkTr, g_lkTxWait, g_lkHold, g_lkIrq;
static unsigned g_lkIrqPrev;
static unsigned char g_lkLast;
static int  g_lkPatched;
/* bytes of the message being sent: handed to the other side only when the
   message is complete (TR released), so the receiver never sits in its IRQ
   handler waiting for the rest of a message that is still on the network */
static unsigned char g_lkStage[4096];
static int  g_lkStageN, g_lkStageAge;
static HANDLE g_lkEvt;                   /* wakes the UDP thread */
static HANDLE g_lkRxEvt;                 /* udp: set when bytes arrive */
#define LINK_WAIT_CAVE (LINK_CAVE + 0xA0)
#define LINK_WAIT_MS   50
#define LINK_TOKEN_CAVE (LINK_CAVE + 0xC0)
static LONG g_lkGranted;                 /* game frames we let run (one per token check) */
static int  g_lkLead;                    /* frames we may run ahead of the other cabinet */
static volatile LONG g_lkCommitted;      /* bytes handed to the transport so far */
static volatile LONG g_lkTokPos;         /* stream position of our last token */
unsigned    g_lkWrRet = LINK_IOW_RET;

static int RingCount(LinkRing* r) { return (int)(r->wr - r->rd) & (RING_SIZE - 1); }
static void RingPut(LinkRing* r, unsigned char c) {
    LONG w = r->wr;
    if (((w + 1) & (RING_SIZE - 1)) == (r->rd & (RING_SIZE - 1))) return;   /* full: drop */
    r->b[w & (RING_SIZE - 1)] = c;
    MemoryBarrier();
    r->wr = (w + 1) & (RING_SIZE - 1);
}
/* append n bytes, made visible to the reader all at once */
static void RingPutMany(LinkRing* r, const unsigned char* c, int n) {
    LONG w = r->wr;
    for (int i = 0; i < n; i++) {
        if (((w + 1) & (RING_SIZE - 1)) == (r->rd & (RING_SIZE - 1))) break;   /* full */
        r->b[w & (RING_SIZE - 1)] = c[i];
        w = (w + 1) & (RING_SIZE - 1);
    }
    MemoryBarrier();
    r->wr = w;
}
static int RingGet(LinkRing* r) {
    LONG rd = r->rd;
    if (rd == r->wr) return -1;
    unsigned char c = r->b[rd & (RING_SIZE - 1)];
    MemoryBarrier();
    r->rd = (rd + 1) & (RING_SIZE - 1);
    return c;
}

#define RX (&g_lk->ring[g_lkSide])
#define TX (&g_lk->ring[g_lkSide ^ 1])

/* ---------------------------------------------------------------- UDP ---- */
/* In udp mode g_lk is private memory: ring[side^1] is the outgoing stream
 * (drained by this thread), ring[side] the incoming one. Each datagram:
 *   u32 magic, u32 session, u32 seq of first byte, u32 ack (next byte we
 *   expect), u8 rts, then data bytes. Unacked bytes are re-sent every 30 ms.
 * The session id is random per start: when the other PC restarts the game,
 * both streams start over instead of waiting forever for old bytes. */
#define UDP_HDR 25
#define UDP_MODMAGIC 0x524B4D31u /* "RKM1": u8 cabinet, the PS1 models choices */
#define UDP_MAGIC 0x524B4C33u   /* "RKL3": byte 16 = rts | cabinet << 4, u32 tokens, u32 token position */
static SOCKET g_lkSock = INVALID_SOCKET;
static struct sockaddr_in g_lkPeer;
static unsigned char g_lkUnacked[RING_SIZE];
static unsigned g_lkSendBase, g_lkSendNext, g_lkRecvNext, g_lkSession, g_lkPeerSession;
/* diagnostics for the log: longest gap between packets from the other PC, between its sync
   tokens, and between our own displayed frames */
static volatile DWORD g_lkPktGapMax, g_lkTokGapMax, g_lkFrameMax;

/* the other side says it is the same cabinet as us (both "Cabinato 1", or
   this PC's own address typed as the other PC): its data would derail the
   game's link protocol (and crash it), so it is ignored, with one warning */
static DWORD WINAPI LinkSameIdWarning(LPVOID self) {
    MessageBoxW(NULL, self ? TR(L"Nel launcher hai inserito l'indirizzo di QUESTO PC come indirizzo dell'host.\n"
                                L"Serve l'indirizzo dell'altro PC (quello che il suo launcher mostra come \"Sei l'host: ...\").",
                                L"In the launcher you entered the address of THIS PC as the host's address.\n"
                                L"You need the other PC's address (its launcher shows it as \"You are the host: ...\").")
                           : TR(L"L'altro PC e' impostato con lo stesso numero di cabinato.\n"
                                L"Su un PC scegli \"Ospita la partita\" e sull'altro \"Unisciti a un host\".",
                                L"The other PC is set to the same cabinet number.\n"
                                L"On one PC choose \"Host the game\" and on the other \"Join a host\"."),
                TR(L"Radikal Bikers - collegamento", L"Radikal Bikers - link"), MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
    return 0;
}

static DWORD WINAPI LinkUdpThread(LPVOID unused) {
    (void)unused;
    unsigned char pkt[1400], in[1400];
    DWORD lastSend = 0;
    WSAEVENT sockEvt = WSACreateEvent();
    WSAEventSelect(g_lkSock, sockEvt, FD_READ);          /* also makes the socket non-blocking */
    HANDLE waits[2] = { sockEvt, g_lkEvt };
    for (;;) {
        WaitForMultipleObjects(2, waits, FALSE, 30);
        WSAResetEvent(sockEvt);
        /* receive everything pending */
        for (;;) {
            struct sockaddr_in from; int fl = sizeof from;
            int n = recvfrom(g_lkSock, (char*)pkt, sizeof pkt, 0, (struct sockaddr*)&from, &fl);
            if (n == SOCKET_ERROR) {
                if (WSAGetLastError() == WSAEWOULDBLOCK) break;
                continue;                                /* e.g. ICMP port unreachable */
            }
            if (n >= 5 + PM_CHOICES && *(unsigned*)pkt == UDP_MODMAGIC) {   /* the other PC's PS1 models choices */
                if (pkt[4] != (unsigned char)g_lkId) {
                    for (int k = 0; k < PM_CHOICES; k++) g_pmRemote[k] = pkt[5 + k];
                    g_pmRemoteT = GetTickCount();
                }
                continue;
            }
            if (n < UDP_HDR || *(unsigned*)pkt != UDP_MAGIC) continue;
            unsigned sess = *(unsigned*)(pkt + 4);
            if (sess == g_lkSession || (pkt[16] >> 4) == (unsigned)g_lkId) {
                static int warned;
                if (!warned) { warned = 1; CreateThread(NULL, 0, LinkSameIdWarning, (LPVOID)(INT_PTR)(sess == g_lkSession), 0, NULL); }
                continue;
            }
            if (g_lkPeer.sin_port == 0) g_lkPeer = from;           /* learn the peer */
            unsigned seq = *(unsigned*)(pkt + 8), ack = *(unsigned*)(pkt + 12);
            if (sess != g_lkPeerSession) {        /* other side (re)started: take its */
                g_lkPeerSession = sess;           /* stream from where it is now (our own */
                g_lkRecvNext = seq;               /* stream is realigned by the other side) */
                g_lk->tokens[g_lkSide ^ 1] = 0;
            }
            g_lk->rts[g_lkSide ^ 1] = pkt[16] & 1;
            g_lk->alive[g_lkSide ^ 1] = GetTickCount();
            {
                static DWORD lastPkt; DWORD tnow = timeGetTime();
                if (lastPkt && tnow - lastPkt < 10000 && tnow - lastPkt > g_lkPktGapMax) g_lkPktGapMax = tnow - lastPkt;
                lastPkt = tnow;
            }
            if ((int)(ack - g_lkSendBase) > 0 && (int)(ack - g_lkSendNext) <= 0) g_lkSendBase = ack;
            int m = 0;
            for (int i = UDP_HDR; i < n; i++, seq++)
                if (seq == g_lkRecvNext) { in[m++] = pkt[i]; g_lkRecvNext++; }
            if (m) { RingPutMany(RX, in, m); SetEvent(g_lkRxEvt); }
            /* its sync tokens count once the bytes sent before them are here */
            unsigned tok = *(unsigned*)(pkt + 17), tokPos = *(unsigned*)(pkt + 21);
            if ((int)(g_lkRecvNext - tokPos) >= 0 && (int)(tok - (unsigned)g_lk->tokens[g_lkSide ^ 1]) > 0) {
                g_lk->tokens[g_lkSide ^ 1] = (LONG)tok;
                SetEvent(g_lkRxEvt);
                static DWORD lastTok; DWORD tnow = timeGetTime();
                if (lastTok && tnow - lastTok < 10000 && tnow - lastTok > g_lkTokGapMax) g_lkTokGapMax = tnow - lastTok;
                lastTok = tnow;
            }
        }
        /* new outgoing bytes */
        int c, fresh = 0;
        while (g_lkSendNext - g_lkSendBase < RING_SIZE - 1 && (c = RingGet(TX)) >= 0) {
            g_lkUnacked[g_lkSendNext & (RING_SIZE - 1)] = (unsigned char)c;
            g_lkSendNext++; fresh = 1;
        }
        DWORD now = GetTickCount();
        static LONG lastTok;
        LONG curTok = g_lk->tokens[g_lkSide];
        if (curTok != lastTok) { lastTok = curTok; fresh = 1; }   /* a sync token goes out at once */
        if (g_lkPeer.sin_port && (fresh || now - lastSend >= 30)) {
            unsigned n = g_lkSendNext - g_lkSendBase;
            if (n > sizeof pkt - UDP_HDR) n = sizeof pkt - UDP_HDR;
            *(unsigned*)pkt = UDP_MAGIC;
            *(unsigned*)(pkt + 4) = g_lkSession;
            *(unsigned*)(pkt + 8) = g_lkSendBase;
            *(unsigned*)(pkt + 12) = g_lkRecvNext;
            pkt[16] = (unsigned char)((g_lk->rts[g_lkSide] ? 1 : 0) | (g_lkId << 4));
            unsigned tok = (unsigned)g_lk->tokens[g_lkSide];
            MemoryBarrier();
            *(unsigned*)(pkt + 17) = tok;
            *(unsigned*)(pkt + 21) = (unsigned)g_lkTokPos;
            for (unsigned i = 0; i < n; i++) pkt[UDP_HDR + i] = g_lkUnacked[(g_lkSendBase + i) & (RING_SIZE - 1)];
            sendto(g_lkSock, (const char*)pkt, UDP_HDR + n, 0, (struct sockaddr*)&g_lkPeer, sizeof g_lkPeer);
            lastSend = now;
        }
        {   /* once a second, a separate small datagram with our PS1 models choices (older
               versions of the DLL drop it: other magic) */
            static DWORD lastMod;
            if (g_lkPeer.sin_port && now - lastMod >= 1000) {
                unsigned char mp[5 + PM_CHOICES];
                *(unsigned*)mp = UDP_MODMAGIC; mp[4] = (unsigned char)g_lkId;
                for (int k = 0; k < PM_CHOICES; k++) mp[5 + k] = (unsigned char)g_pmWant[k];
                sendto(g_lkSock, (const char*)mp, sizeof mp, 0, (struct sockaddr*)&g_lkPeer, sizeof g_lkPeer);
                lastMod = now;
            }
        }
    }
    return 0;
}

static int LinkUdpStart(const char* ini) {
    char peer[64]; WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w)) return 0;
    g_lkSession = GetTickCount() ^ (GetCurrentProcessId() << 16) ^ 0x9E3779B9u;
    int port = GetPrivateProfileIntA("Link", "Port", 27500, ini);
    GetPrivateProfileStringA("Link", "Peer", "", peer, sizeof peer, ini);
    g_lkSock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_lkSock == INVALID_SOCKET) return 0;
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET; a.sin_port = htons((u_short)port); a.sin_addr.s_addr = INADDR_ANY;
    if (bind(g_lkSock, (struct sockaddr*)&a, sizeof a)) return 0;
    memset(&g_lkPeer, 0, sizeof g_lkPeer);
    if (peer[0]) {
        char* colon = strchr(peer, ':');
        int pport = port;
        if (colon) { *colon = 0; pport = atoi(colon + 1); }
        g_lkPeer.sin_family = AF_INET;
        g_lkPeer.sin_addr.s_addr = inet_addr(peer);
        g_lkPeer.sin_port = htons((u_short)pport);
    }
    g_lkEvt = CreateEventA(NULL, FALSE, FALSE, NULL);
    g_lkRxEvt = CreateEventA(NULL, FALSE, FALSE, NULL);
    CreateThread(NULL, 0, LinkUdpThread, NULL, 0, NULL);
    return 1;
}

/* ------------------------------------------------------- serial chip ---- */
static void SetIrq(unsigned level) { ((void (__cdecl*)(unsigned))LINK_SET_IRQ)(level); }

static unsigned char LinkStatus(void) {
    int ready;
    if (g_lkTxWait) ready = 0;                       /* our byte is "on the wire" */
    else if (g_lkHold > 0) { g_lkHold--; ready = 1; } /* just read a byte */
    else ready = RingCount(RX) == 0;                 /* 0 = a byte is waiting */
    int peerRts = g_lk->rts[g_lkSide ^ 1];
    return (unsigned char)(ready | (peerRts ? 2 : 0));
}

static void LinkDataRead(void) {
    if (g_lkTxWait) {                                /* sender's read: byte time is over, */
        g_lkTxWait = 0;                              /* line READY again even if bytes from */
        g_lkHold = 4;                                /* the other side are already waiting */
    } else {                                           /* receiving */
        int c = RingGet(RX);
        if (c >= 0) g_lkLast = (unsigned char)c;
        g_lkHold = 4;                                /* READY stays high a moment */
    }
    if (g_lkIrq) {                                   /* drop IRQ 6 */
        g_lkIrq = 0;
        if (LINK_INT_LEVEL == 0x600) SetIrq(g_lkIrqPrev);
    }
    *M68K(0x510103) = g_lkLast;
}

static void LinkCommit(void) {
    if (!g_lkStageN) return;
    RingPutMany(TX, g_lkStage, g_lkStageN);
    g_lkCommitted += g_lkStageN;
    g_lkStageN = 0; g_lkStageAge = 0;
    if (g_lkEvt) SetEvent(g_lkEvt);
}

/* Linked race = frame lockstep: every frame cabinet 2 sends a sync token
 * (0xFDFD) and cabinet 1 sends one back; each waits at the start of a frame
 * for the other's token (flag $FE4B84, set by the serial IRQ). That is one
 * network round trip per frame: fine on the arcade's cable, but over the
 * Internet (36 ms ping = 2+ frames) the game ran at 40 % speed.
 * Now the tokens travel out of band as a counter (ROM send sites 0x6A8 and
 * 0xA22 -> LINK_TOKEN_CAVE -> magic 0x5101F7), and at the check (0x66A /
 * 0x6F6 -> LINK_WAIT_CAVE -> 0x5101F5) a cabinet may run up to g_lkLead
 * frames ahead of the tokens it has received: both games keep 60 fps and the
 * other bike is simply shown with the network delay, as in modern online
 * games. Only when the other side falls further behind do we wait for it. */
unsigned g_lkWaitN, g_lkWaitMs, g_lkWaitTo, g_lkWaitCalls, g_lkHist[16];
static int LinkMayRun(void) { return (LONG)(g_lkGranted - g_lk->tokens[g_lkSide ^ 1]) < g_lkLead; }
static void LinkGrant(void) { g_lkGranted++; W16(0xFE4B84, 1); }

/* Too far ahead: hold the whole game here until the other side catches up.
   The game itself gives up after 8 vblanks without the token ("No linked");
   letting vblanks pass while waiting (as before) added up in heavy scenes
   (Diavola) until the link dropped. A full hold is just a short hitch.
   If the other side is really gone (nothing for LINK_HOLD_MS), fall back to
   short waits so the game can notice and drop the link by itself. */
#define LINK_HOLD_MS 1500
static int g_lkStarving;
static DWORD g_lkWaitMax;
static void LinkWaitPeer(void) {
    g_lkWaitCalls++;
    if (R16(0xFE4B84)) return;
    /* One game frame per displayed frame (two while catching up). Cabinet 2
       does not wait for its own vblank: it starts a frame as soon as it gets
       the go, so without this it ran its whole lead at once and then sat
       blocked, showing ~20 fps although the race ran at full speed. */
    static DWORD curFrame = ~0u; static int grants;
    DWORD frame = *(volatile DWORD*)0x0B5CA7C4u;
    if (frame != curFrame) { curFrame = frame; grants = 0; }
    LONG ahead = g_lkGranted - g_lk->tokens[g_lkSide ^ 1];
    int perFrame = ahead < -1 ? 2 : 1;
    if (ahead < g_lkLead) {
        if (grants < perFrame) { LinkGrant(); grants++; g_lkStarving = 0; }
        return;                                  /* else STOP until the next vblank */
    }
    /* too far ahead: normally just let this vblank pass; but after 4 vblanks
       without the other side (the game gives up at 8: "No linked") hold the
       whole game here until it is back */
    if (R32(0xFE435C) < 4) return;
    if (g_lkStarving) {                          /* other side silent: once per frame */
        static DWORD lastFrame = ~0u;
        if (frame == lastFrame) return;
        lastFrame = frame;
    }
    DWORD t0 = timeGetTime(), limit = g_lkStarving ? LINK_WAIT_MS : LINK_HOLD_MS;
    while (!LinkMayRun() && timeGetTime() - t0 < limit) {
        if (g_lkRxEvt) WaitForSingleObject(g_lkRxEvt, 1);
        else SwitchToThread();
    }
    DWORD w = timeGetTime() - t0;
    g_lkWaitN++; g_lkWaitMs += w; g_lkHist[w / 4 < 15 ? w / 4 : 15]++;
    if (w > g_lkWaitMax) g_lkWaitMax = w;
    if (LinkMayRun()) { LinkGrant(); grants++; g_lkStarving = 0; }
    else { g_lkWaitTo++; g_lkStarving = 1; }
}

/* radikalb_link.log next to the game: one line every 5 s while linked */
static char g_lkLog[MAX_PATH];
static void LinkLog(void) {
    static DWORD last; static unsigned prevGame, prevHost, prevWaitN, prevWaitMs, prevTo; static LONG prevMine, prevPeer;
    DWORD now = timeGetTime();
    if (!g_lkLog[0] || now - last < 5000) return;
    last = now;
    unsigned game = R16(0xFE6058), host = *(volatile DWORD*)0x0B5CA7C4u;
    LONG mine = g_lk->tokens[g_lkSide], peer = g_lk->tokens[g_lkSide ^ 1];
    SYSTEMTIME t; GetLocalTime(&t);
    char line[320];
    wsprintfA(line, "%02d:%02d:%02d cab%d mode=%d gs=%d game=%u/5s host=%u/5s tok mine=+%ld peer=+%ld ahead=%ld/%d "
                    "waits=%u (%u ms, max %u) timeouts=%u unacked=%u rx=%d peerAge=%lu ms | max gaps: packets %u ms, peer tokens %u ms, own frame %u ms\r\n",
              t.wHour, t.wMinute, t.wSecond, g_lkId, R16(0xFE4376), R16(0xFE42DA),
              (game - prevGame) & 0xFFFF, host - prevHost, mine - prevMine, peer - prevPeer,
              g_lkGranted - peer, g_lkLead, g_lkWaitN - prevWaitN, g_lkWaitMs - prevWaitMs, g_lkWaitMax,
              g_lkWaitTo - prevTo, g_lkUdp ? g_lkSendNext - g_lkSendBase : 0, RingCount(RX),
              (unsigned long)(GetTickCount() - (DWORD)g_lk->alive[g_lkSide ^ 1]),
              g_lkPktGapMax, g_lkTokGapMax, g_lkFrameMax);
    g_lkPktGapMax = g_lkTokGapMax = g_lkFrameMax = 0;
    prevGame = game; prevHost = host; prevWaitN = g_lkWaitN; prevWaitMs = g_lkWaitMs; prevTo = g_lkWaitTo;
    prevMine = mine; prevPeer = peer; g_lkWaitMax = 0;
    HANDLE f = CreateFileA(g_lkLog, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, 0, NULL);
    if (f != INVALID_HANDLE_VALUE) { DWORD wr; WriteFile(f, line, lstrlenA(line), &wr, NULL); CloseHandle(f); }
}

/* our token: after the bytes sent before it, as on the cable */
static void LinkSendToken(void) {
    LinkCommit();
    g_lkTokPos = g_lkCommitted;
    MemoryBarrier();
    InterlockedIncrement(&g_lk->tokens[g_lkSide]);
    if (g_lkEvt) SetEvent(g_lkEvt);
}

/* called by LinkWriteStub for every 68k I/O write; 1 = handled here */
int __cdecl LinkWrite(unsigned addr, unsigned data, unsigned size) {
    (void)size;
    if (!g_lkOn) return 0;
    switch (addr) {
    case 0x5101F1: { unsigned char* s = M68K(0x510101); *s = (*s & ~3) | LinkStatus(); return 1; }
    case 0x5101F3: LinkDataRead(); return 1;
    case 0x5101F5: LinkWaitPeer(); return 1;
    case 0x5101F7: LinkSendToken(); return 1;
    case 0x510105:
        if (g_lkStageN == sizeof g_lkStage) LinkCommit();
        g_lkStage[g_lkStageN++] = (unsigned char)data;
        if (!g_lkTr) LinkCommit();                   /* sent outside a TR frame */
        g_lkTxWait = 1; g_lkHold = 0; return 1;
    case 0x510103: g_lkTr = data & 1; LinkCommit(); return 1;   /* message start/end */
    case 0x51010B: g_lk->rts[g_lkSide] = !(data & 1); return 1;
    }
    return 0;
}

void LinkWriteStub(void);
__asm__(
    ".globl _LinkWriteStub\n"
    "_LinkWriteStub:\n"
    "    pushl 12(%esp)\n"
    "    pushl 12(%esp)\n"
    "    pushl 12(%esp)\n"
    "    call _LinkWrite\n"
    "    addl $12, %esp\n"
    "    testl %eax, %eax\n"
    "    jz 1f\n"
    "    ret\n"
    "1:  movl 4(%esp), %ecx\n"
    "    cmpl $0x510127, %ecx\n"
    "    jmp *_g_lkWrRet\n"
);

/* ROM: redirect the status polls and data reads to the caves */
static int LinkPatchRom(void) {
    static const unsigned char btst0[8] = { 0x08,0x39,0x00,0x00,0x00,0x51,0x01,0x01 };
    static const unsigned char btst1[8] = { 0x08,0x39,0x00,0x01,0x00,0x51,0x01,0x01 };
    unsigned char* rom = M68K(0);
    unsigned char* c = M68K(LINK_CAVE);
    if (c[0] != 0xFF && c[0] != 0x42) return 0;
    if (rom[0x1F0C] != 0x13 || rom[0x1F0D] != 0xC1) return 0;   /* move.b d1,$510105 */
    /* cave 0/1: clr.b $5101F1 ; btst #n,$510101 ; rts
       cave 2+r: clr.b $5101F3 ; move.b $510103,dr ; rts */
    for (int k = 0; k < 10; k++) {
        unsigned char* q = c + 16 * k;
        q[0] = 0x42; q[1] = 0x39; q[2] = 0x00; q[3] = 0x51; q[4] = 0x01; q[5] = k < 2 ? 0xF1 : 0xF3;
        if (k < 2) { memcpy(q + 6, k ? btst1 : btst0, 8); q[14] = 0x4E; q[15] = 0x75; }
        else {
            unsigned r = k - 2;
            q[6] = (unsigned char)(0x10 | (r << 1)); q[7] = 0x39;
            q[8] = 0x00; q[9] = 0x51; q[10] = 0x01; q[11] = 0x03; q[12] = 0x4E; q[13] = 0x75;
        }
    }
    /* wait cave: clr.b $5101F5 ; tst.w $FE4B84 ; bne.s 1f ; stop #$2000 ;
                  1: tst.w $FE4B84 ; rts */
    static const unsigned char waitCave[26] = {
        0x42,0x39,0x00,0x51,0x01,0xF5, 0x4A,0x79,0x00,0xFE,0x4B,0x84, 0x66,0x04,
        0x4E,0x72,0x20,0x00, 0x4A,0x79,0x00,0xFE,0x4B,0x84, 0x4E,0x75 };
    static const unsigned char tstTok[6] = { 0x4A,0x79,0x00,0xFE,0x4B,0x84 };
    memcpy(M68K(LINK_WAIT_CAVE), waitCave, sizeof waitCave);
    static const unsigned kTokSites[2] = { 0x66A, 0x6F6 };   /* cabinet 1 / cabinet 2 */
    for (int i = 0; i < 2; i++) {
        unsigned char* p = rom + kTokSites[i];
        if (!memcmp(p, tstTok, 6)) {
            p[0] = 0x4E; p[1] = 0xB9; p[2] = 0; p[3] = (unsigned char)(LINK_WAIT_CAVE >> 16);
            p[4] = (unsigned char)(LINK_WAIT_CAVE >> 8); p[5] = (unsigned char)LINK_WAIT_CAVE;
        }
    }
    /* token cave: clr.b $5101F7 ; rts */
    static const unsigned char tokCave[8] = { 0x42,0x39,0x00,0x51,0x01,0xF7, 0x4E,0x75 };
    memcpy(M68K(LINK_TOKEN_CAVE), tokCave, sizeof tokCave);
    /* cabinet 1: trap #7 ; tst.w d1 ; bne -2 ; move.w #$FDFD,d1 ; trap #8 */
    static const unsigned char send1[12] = { 0x4E,0x47, 0x4A,0x41, 0x66,0xFA, 0x32,0x3C,0xFD,0xFD, 0x4E,0x48 };
    /* cabinet 2: move.w #$FDFD,d1 ; jsr $2116 */
    static const unsigned char send2[10] = { 0x32,0x3C,0xFD,0xFD, 0x4E,0xB9,0x00,0x00,0x21,0x16 };
    unsigned char jsrTok[6] = { 0x4E,0xB9, 0, (unsigned char)(LINK_TOKEN_CAVE >> 16),
                                (unsigned char)(LINK_TOKEN_CAVE >> 8), (unsigned char)LINK_TOKEN_CAVE };
    if (!memcmp(rom + 0x6A8, send1, 12)) {
        memcpy(rom + 0x6A8, jsrTok, 6);
        for (int i = 6; i < 12; i += 2) { rom[0x6A8 + i] = 0x4E; rom[0x6A9 + i] = 0x71; }
    }
    if (!memcmp(rom + 0xA22, send2, 10)) {
        memcpy(rom + 0xA22, jsrTok, 6);
        for (int i = 6; i < 10; i += 2) { rom[0xA22 + i] = 0x4E; rom[0xA23 + i] = 0x71; }
    }
    int nb = 0, nr = 0;
    for (unsigned a = 0; a < 0x40000; a += 2) {
        unsigned char* p = rom + a;
        unsigned cave = 0;
        if (a >= LINK_CAVE && a < LINK_CAVE + 0x100) continue;     /* our own routines */
        if (!memcmp(p, btst0, 8)) cave = LINK_CAVE;
        else if (!memcmp(p, btst1, 8)) cave = LINK_CAVE + 16;
        if (cave) {
            p[0] = 0x4E; p[1] = 0xB9; p[2] = 0; p[3] = (unsigned char)(cave >> 16);
            p[4] = (unsigned char)(cave >> 8); p[5] = (unsigned char)cave; p[6] = 0x4E; p[7] = 0x71;
            nb++; a += 6; continue;
        }
        /* move.b $510103.l,dN = 0x1039|N<<9 */
        if ((p[0] & 0xF1) == 0x10 && p[1] == 0x39 && p[2] == 0 && p[3] == 0x51 && p[4] == 0x01 && p[5] == 0x03) {
            unsigned r = (p[0] >> 1) & 7;
            cave = LINK_CAVE + 32 + 16 * r;
            p[0] = 0x4E; p[1] = 0xB9; p[2] = 0; p[3] = (unsigned char)(cave >> 16);
            p[4] = (unsigned char)(cave >> 8); p[5] = (unsigned char)cave;
            nr++; a += 4;
        }
    }
    char msg[96]; wsprintfA(msg, "[link] id %d side %d: %d status polls, %d data reads patched\n", g_lkId, g_lkSide, nb, nr);
    OutputDebugStringA(msg);
    return 1;
}

/* Moving the window: Windows runs its own modal loop until the mouse is
 * released, so the emulator's main loop (0x402744) stops and the other
 * cabinet drops the link after 8 frames ("No linked"). While the window is
 * being moved/sized or a menu is open, a timer runs the same frame body as
 * the main loop (0x402749..0x4027A5). */
#define LINK_HWND   (*(HWND*)0x0B5CA7B8u)
#define LINK_DEV    (*(void***)0x0B5CB814u)
#define LINK_TIMER  0x524B
static WNDPROC g_lkOldProc;
static int g_lkModal, g_lkInFrame;

static void LinkRunFrame(void) {
    void** dev = LINK_DEV;
    if (!dev || g_lkInFrame) return;
    g_lkInFrame = 1;
    void** vt = *(void***)dev;
    ((long (__stdcall*)(void*))vt[34])(dev);                                   /* BeginScene */
    ((long (__stdcall*)(void*, DWORD, void*, DWORD, DWORD, float, DWORD))vt[36])(dev, 0, 0, 3, 0, 1.0f, 0);   /* Clear */
    ((void (__cdecl*)(void))0x004081D0)();                                      /* emulate + draw */
    ((long (__stdcall*)(void*))vt[35])(dev);                                   /* EndScene */
    ((long (__stdcall*)(void*, void*, void*, void*, void*))vt[15])(dev, 0, 0, 0, 0);   /* Present */
    (*(volatile DWORD*)0x0B5CA7C4u)++;
    ((void (__cdecl*)(void))0x00401660)();                                      /* 60 Hz pacing */
    ((void (__cdecl*)(void))0x00401590)();                                      /* fps title */
    g_lkInFrame = 0;
}

static LRESULT CALLBACK LinkWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_ENTERSIZEMOVE: case WM_ENTERMENULOOP:
        g_lkModal = 1; SetTimer(h, LINK_TIMER, 1, NULL); break;
    case WM_EXITSIZEMOVE: case WM_EXITMENULOOP:
        g_lkModal = 0; KillTimer(h, LINK_TIMER); break;
    case WM_TIMER:
        if (w == LINK_TIMER) { if (g_lkModal) LinkRunFrame(); return 0; }
        break;
    }
    return CallWindowProcA(g_lkOldProc, h, m, w, l);
}

/* every CPU slice (~100 per frame): keep the setting, raise IRQ 6 */
static int __cdecl LinkSlice(int cycles, void* ctx) {
    if (!g_lkPatched) g_lkPatched = LinkPatchRom();
    if (!g_lkOldProc && LINK_HWND && IsWindow(LINK_HWND))
        g_lkOldProc = (WNDPROC)SetWindowLongPtrA(LINK_HWND, GWLP_WNDPROC, (LONG_PTR)LinkWndProc);
    if (g_lkPatched) {
        *M68K(LINK_ID_RAM) = (unsigned char)g_lkId;
        g_lk->alive[g_lkSide] = GetTickCount();
        g_pmLinkId = g_lkId;
        if (!g_lkUdp) {                  /* second copy on this PC: the mod choices through the shared memory */
            for (int k = 0; k < PM_CHOICES && k < 8; k++) g_lk->mod[g_lkSide][k] = g_pmWant[k];
            if (g_lk->alive[g_lkSide ^ 1] && GetTickCount() - (DWORD)g_lk->alive[g_lkSide ^ 1] < 3000) {
                for (int k = 0; k < PM_CHOICES && k < 8; k++) g_pmRemote[k] = (unsigned char)g_lk->mod[g_lkSide ^ 1][k];
                g_pmRemoteT = GetTickCount();
            }
        }
        if (g_lkStageN && (!g_lkTr || ++g_lkStageAge >= 60)) LinkCommit();
        if (R16(0xFE4376) != 7) g_lkGranted = g_lk->tokens[g_lkSide ^ 1];   /* not in a linked race */
        {
            static DWORD lastFrameNo, lastFrameT;
            DWORD fno = *(volatile DWORD*)0x0B5CA7C4u, tnow = timeGetTime();
            if (fno != lastFrameNo) {
                if (lastFrameT && tnow - lastFrameT > g_lkFrameMax) g_lkFrameMax = tnow - lastFrameT;
                lastFrameNo = fno; lastFrameT = tnow;
            }
        }
        LinkLog();   /* TR left on: flush after ~half a frame */
        /* level-triggered: (re)assert while bytes wait; the vblank IRQ can
           overwrite the single Musashi level, so check every slice */
        if (RingCount(RX) && !g_lkTxWait && LINK_INT_LEVEL < 0x600) {
            g_lkIrqPrev = LINK_INT_LEVEL >> 8;
            g_lkIrq = 1;
            SetIrq(6);
        }
    }
    return ((int (__cdecl*)(int, void*))LINK_CPU_RUN)(cycles, ctx);
}

/* Same PC: the first copy started is cabinet 1, the second cabinet 2. Named
   mutexes, released by Windows when a copy exits or crashes. Claimed as soon
   as the launcher knows the link is "same PC", so each copy's launcher can
   show and save its own settings (profile "Copia 1" / "Copia 2"). */
static HANDLE g_lkMutex;
static int g_lkLocalId;
static int LinkClaimLocal(void) {
    static const char* names[2] = { "Local\\RadikalBikersLinkCab1", "Local\\RadikalBikersLinkCab2" };
    if (g_lkLocalId) return g_lkLocalId;
    for (int i = 0; i < 2; i++) {
        HANDLE m = CreateMutexA(NULL, FALSE, names[i]);
        if (m && GetLastError() != ERROR_ALREADY_EXISTS) { g_lkMutex = m; g_lkLocalId = i + 1; return g_lkLocalId; }
        if (m) CloseHandle(m);
    }
    return 0;                                   /* a third copy plays alone */
}
static void LinkReleaseLocal(void) {
    if (g_lkMutex) CloseHandle(g_lkMutex);
    g_lkMutex = NULL; g_lkLocalId = 0;
}

static void InstallLink(const char* ini) {
    char mode[16];
    g_lkId = GetPrivateProfileIntA("Link", "Id", 0, ini);
    if (g_lkId != 1 && g_lkId != 2) return;
    GetPrivateProfileStringA("Link", "Mode", "local", mode, sizeof mode, ini);
    g_lkUdp = !lstrcmpiA(mode, "udp");
    {
        char* p;
        GetModuleFileNameA(NULL, g_lkLog, MAX_PATH);
        p = strrchr(g_lkLog, '\\');
        strcpy(p ? p + 1 : g_lkLog, "radikalb_link.log");
        DeleteFileA(g_lkLog);
    }
    /* frames a cabinet may run ahead: covers the network round trip */
    g_lkLead = GetPrivateProfileIntA("Link", "MaxLead", g_lkUdp ? 6 : 2, ini);
    if (g_lkLead < 1) g_lkLead = 1;
    if (g_lkLead > 30) g_lkLead = 30;
    if (!g_lkUdp) {
        /* same PC: cabinet number by start order, whatever the ini says
           (two copies from one folder share the ini) */
        g_lkId = LinkClaimLocal();
        if (!g_lkId) return;
    }
    g_lkSide = g_lkId - 1;

    if (g_lkUdp) {
        g_lk = (LinkShared*)VirtualAlloc(NULL, sizeof(LinkShared), MEM_COMMIT, PAGE_READWRITE);
        if (!g_lk) return;
        g_lk->rts[0] = g_lk->rts[1] = 1;
        if (!LinkUdpStart(ini)) return;
    } else {
        HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                      sizeof(LinkShared), "Local\\RadikalBikersLink");
        if (!h) return;
        int created = GetLastError() != ERROR_ALREADY_EXISTS;
        g_lk = (LinkShared*)MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LinkShared));
        if (!g_lk) return;
        if (created || g_lk->magic != 0x4B4E494D) {
            g_lk->rts[0] = g_lk->rts[1] = 1;
            g_lk->magic = 0x4B4E494D;
        }
        /* start clean: drop stale bytes addressed to us */
        RX->rd = RX->wr;
        g_lk->rts[g_lkSide] = 1;
    }

    unsigned char* iow = (unsigned char*)LINK_IOW;
    unsigned char* sc = (unsigned char*)LINK_SLICE_CALL;
    static const unsigned char iowHead[10] = { 0x8B,0x4C,0x24,0x04, 0x81,0xF9,0x27,0x01,0x51,0x00 };
    if (memcmp(iow, iowHead, 10) || sc[0] != 0xE8
        || (DWORD)(LINK_SLICE_CALL + 5 + *(int*)(sc + 1)) != LINK_CPU_RUN) return;
    DWORD old;
    VirtualProtect(iow, 10, PAGE_EXECUTE_READWRITE, &old);
    iow[0] = 0xE9; *(int*)(iow + 1) = (int)((unsigned char*)LinkWriteStub - (iow + 5));
    VirtualProtect(iow, 10, old, &old);
    VirtualProtect(sc, 5, PAGE_EXECUTE_READWRITE, &old);
    *(int*)(sc + 1) = (int)((unsigned char*)LinkSlice - (sc + 5));
    VirtualProtect(sc, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), NULL, 0);
    g_lkOn = 1;
}
