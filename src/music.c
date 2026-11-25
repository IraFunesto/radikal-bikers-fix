/*
 * External music player (included by dsound_proxy.c).
 *
 * In Radikal Bikers the music is a chain of short pieces (2-9 s) that the
 * 68020 starts one after the other on sound channel 0, counting video frames:
 *     "2c id p0 p1 8c p3 p4"  play sound <id> on channel c
 *     "Cc"                    stop channel c
 * Played by the emulated sound CPU, every join depends on when the command
 * lands in its audio stream, so a game stall or the production granularity
 * makes the music stutter at the joins (e.g. "get out my | way").
 *
 * Here channel-0 "play" commands whose piece exists as <game>\musica\snd_XX.wav
 * are taken away from the sound CPU (it keeps playing all sound effects) and
 * played by this module from its own thread and its own DirectSound buffer:
 *  - pieces are joined back to back, sample exact;
 *  - a piece starts 300 ms after its command and ~250 ms are kept queued; at
 *    the end of a piece, if the next command has not arrived yet (game
 *    stalled), writing waits instead of inserting silence: no gap for stalls
 *     up to ~300 ms;
 *  - a command that arrives in the middle of a piece (scene change) or a
 *    "stop channel 0" cuts at once (short fade);
 *  - when the game's own audio stops (pause, long freeze), the music pauses.
 *  - each piece starts exactly where the game asked for it inside the previous
 *    one (measured in the sound CPU's own audio): joined at the end, or cut
 *    there when the game cuts a piece short on purpose, as the sound CPU did
 *    (otherwise the tail repeats the first syllables of the next piece);
 *  - [Audio] MusicVolume=0..200 (percent) in radikalb_fix.ini.
 *  - whole soundtracks: musica\brano_*.wav + brani.txt (where each piece is in
 *    them); while the game asks for the pieces in the soundtrack's order the
 *    file is played straight on, without joins ([Audio] WholeTracks=0: off).
 * Any WAV (8/16-bit, mono/stereo, any rate) can replace a piece.
 */

#include <stdio.h>
#define MUS_RATE   48000u
#define MUS_BUF    (MUS_RATE * 4u)               /* 1 s ring, 16-bit stereo */
#define MUS_LEAD   (MUS_RATE * 250u / 1000u)     /* frames kept ahead of the play cursor */
#define MUS_FADE   (MUS_RATE * 8u / 1000u)       /* gap on stops */
#define MUS_DELAY  (MUS_RATE * 300u / 1000u)     /* a new piece starts this long after its command */
#define MUS_WAIT_MS 700                         /* max wait at a piece end for the next command */

typedef struct {
    short* pcm; DWORD frames; int tried;  /* 48 kHz stereo */
    int id, prevId, file;                 /* piece id; piece before it in its soundtrack (-1: none) */
} MusPiece;

#define MUS_SEGS 1024
static MusPiece g_mus[MUS_SEGS];          /* 0..255 single pieces, 256.. soundtrack segments */
static int g_musSegs = 256;               /* used entries */
static volatile int g_musSongsReady;
#define MUS_FILES 16
static int g_songFirst[MUS_FILES], g_songCount[MUS_FILES], g_songLoop[MUS_FILES], g_songs;
/* where the game's commands are in the soundtracks: every (file, index) still
   consistent with the commands since the song started */
#define MUS_CANDS 64
static int g_candF[MUS_CANDS], g_candI[MUS_CANDS], g_cands;
static int g_musAhead;                    /* pieces the player has started before the game asked */
#define MUS_QMAX 64
static int g_musQ[MUS_QMAX], g_musQn;     /* pieces the game asked for that the player has not reached yet */
static int SongNext(int f, int i) { return i + 1 < g_songCount[f] ? i + 1 : g_songLoop[f]; }
static char g_musDir[MAX_PATH];
static int g_musOn;
static void* g_musDS;                     /* the game's IDirectSound */
static void** g_musBuf;                   /* our IDirectSoundBuffer */
static CRITICAL_SECTION g_musLock;
static volatile DWORD g_musGameAudioTick; /* last time the game's audio was fed */
static HANDLE g_musLog;                   /* RB_MUSLOG=<file>: test log of player events */
static HANDLE g_musPcm;                   /* RB_MUSPCM=<file>: test copy of everything the player writes */
static void MusLog(const char* fmt, int a, int b) {
    if (!g_musLog) return;
    char line[160], msg[120]; DWORD n;
    wsprintfA(msg, fmt, a, b);
    wsprintfA(line, "%lu %s\r\n", (unsigned long)timeGetTime(), msg);
    WriteFile(g_musLog, line, lstrlenA(line), &n, NULL);
}

/* player state (under g_musLock) */
static int g_musCur = -1, g_musNext = -1;
static DWORD g_musCurPos;                 /* frames of the current piece already written */
static int g_musCutReq, g_musStopReq;
static DWORD g_musWritePos;               /* byte position in our ring */
static LONGLONG g_musWrittenF, g_musPlayedF; static DWORD g_musLastPlay; static int g_musPlayInit;
static int g_musWaiting; static DWORD g_musWaitStart;   /* waiting at a piece end for the next command */
static LONGLONG g_musCurCmd, g_musNextCmd; /* sound CPU audio position (20833 Hz frames) of the commands */
static DWORD g_musNextAt;                 /* frame of the current piece where the next one starts */
static int g_musGain = 256;               /* music volume, 256 = 100 % */
static LONGLONG (*g_musGamePos)(void);    /* sound CPU audio position now (set by dsound_proxy.c) */
/* joins: the pieces were cut at the bar line, so the waveform jumps there (a click).
   The jump is taken out over the first MUS_SMOOTH frames of the next piece. */
#define MUS_SMOOTH ((int)(MUS_RATE * 6 / 1000))
static int g_musLast[2];                  /* last sample written (after volume) */
static int g_musStep[2], g_musStepLeft;   /* jump still being taken out */

/* ---- loading ---------------------------------------------------------- */
/* read any PCM WAV into 48 kHz stereo; trim = drop the silence at both ends */
static short* MusDecode(const char* path, int trim, DWORD* outFrames) {
    *outFrames = 0;
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return NULL;
    DWORD size = GetFileSize(f, NULL), n;
    unsigned char* d = (unsigned char*)HeapAlloc(GetProcessHeap(), 0, size ? size : 1);
    if (!d || !ReadFile(f, d, size, &n, NULL) || n != size) { CloseHandle(f); if (d) HeapFree(GetProcessHeap(), 0, d); return NULL; }
    CloseHandle(f);
    /* walk RIFF chunks */
    int ch = 0, bits = 0; DWORD rate = 0; unsigned char* data = NULL; DWORD dlen = 0;
    if (size >= 12 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WAVE", 4)) {
        for (DWORD o = 12; o + 8 <= size; ) {
            DWORD cl = *(DWORD*)(d + o + 4);
            if (!memcmp(d + o, "fmt ", 4) && cl >= 16) {
                ch = *(WORD*)(d + o + 10); rate = *(DWORD*)(d + o + 12); bits = *(WORD*)(d + o + 22);
            } else if (!memcmp(d + o, "data", 4)) { data = d + o + 8; dlen = cl; if (o + 8 + dlen > size) dlen = size - o - 8; }
            o += 8 + cl + (cl & 1);
        }
    }
    if (!data || (ch != 1 && ch != 2) || (bits != 8 && bits != 16) || rate < 4000) { HeapFree(GetProcessHeap(), 0, d); return NULL; }
    DWORD inF = dlen / (ch * bits / 8);
    #define SMP(i, c) (bits == 16 ? ((short*)data)[(i) * ch + ((c) < ch ? (c) : 0)] \
                                  : (short)((((unsigned char*)data)[(i) * ch + ((c) < ch ? (c) : 0)] - 128) << 8))
    DWORD first = 0, last = inF;
    if (trim) {                                      /* the silence the sound CPU puts around a piece */
        while (first < inF && !SMP(first, 0) && !SMP(first, 1)) first++;
        while (last > first && !SMP(last - 1, 0) && !SMP(last - 1, 1)) last--;
    }
    DWORD srcF = last - first;
    DWORD outF = (DWORD)((unsigned long long)srcF * MUS_RATE / rate);
    short* out = outF ? (short*)HeapAlloc(GetProcessHeap(), 0, outF * 4) : NULL;
    if (out) {
        if (rate == MUS_RATE) {
            for (DWORD j = 0; j < outF; j++) { out[j * 2] = SMP(first + j, 0); out[j * 2 + 1] = SMP(first + j, 1); }
        } else for (DWORD j = 0; j < outF; j++) {      /* linear resampling */
            unsigned long long pos = (unsigned long long)j * rate * 65536 / MUS_RATE;
            DWORD i = first + (DWORD)(pos >> 16), fr = (DWORD)(pos & 0xFFFF);
            DWORD i2 = i + 1 < last ? i + 1 : i;
            for (int c = 0; c < 2; c++)
                out[j * 2 + c] = (short)((SMP(i, c) * (int)(65536 - fr) + SMP(i2, c) * (int)fr) >> 16);
        }
        *outFrames = outF;
    }
    #undef SMP
    HeapFree(GetProcessHeap(), 0, d);
    return out;
}

static void MusLoad(int id) {                       /* single piece snd_XX.wav */
    MusPiece* m = &g_mus[id];
    if (m->tried) return;
    m->tried = 1; m->id = id; m->prevId = -1; m->file = -1;
    char path[MAX_PATH];
    wsprintfA(path, "%s\\snd_%02X.wav", g_musDir, id);
    m->pcm = MusDecode(path, 1, &m->frames);
}

/* Whole soundtracks: musica\brani.txt lists, for every piece of every soundtrack
   file, "file id start frames" (48 kHz frames). Pieces that follow each other in
   the file are played straight on from the file: no join at all. */
static DWORD WINAPI MusLoadSongs(LPVOID unused) {
    (void)unused;
    char path[MAX_PATH], files[16][64]; short* pcm[16]; DWORD frames[16]; int nf = 0;
    wsprintfA(path, "%s\\brani.txt", g_musDir);
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    DWORD size = GetFileSize(f, NULL), n;
    char* t = (char*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, size + 1);
    if (!t || !ReadFile(f, t, size, &n, NULL)) { CloseHandle(f); return 0; }
    CloseHandle(f);
    int segs = 256, prevFile = -1, prevId = -1;
    for (char* line = t; line && *line; ) {
        char* next = strchr(line, '\n');
        if (next) *next++ = 0;
        char name[64]; unsigned id, start, len;
        if (!strncmp(line, "loop ", 5) && sscanf(line + 5, "%63s %u", name, &start) == 2) {
            for (int fi = 0; fi < nf; fi++)
                if (!lstrcmpiA(files[fi], name) && (int)start < g_songCount[fi]) g_songLoop[fi] = (int)start;
        } else if (line[0] != '#' && sscanf(line, "%63s %x %u %u", name, &id, &start, &len) == 4 && id < 256 && segs < MUS_SEGS) {
            int fi;
            for (fi = 0; fi < nf && lstrcmpiA(files[fi], name); fi++) {}
            if (fi == nf && nf < 16) {
                lstrcpyA(files[nf], name);
                g_songFirst[nf] = segs; g_songCount[nf] = 0; g_songLoop[nf] = -1;
                wsprintfA(path, "%s\\%s", g_musDir, name);
                pcm[nf] = MusDecode(path, 0, &frames[nf]);
                MusLog(pcm[nf] ? "soundtrack %s loaded" : "soundtrack %s missing", (int)(INT_PTR)files[nf], 0);
                nf++;
            }
            if (fi < nf && pcm[fi] && start < frames[fi]) {
                if (start + len > frames[fi]) len = frames[fi] - start;
                MusPiece* m = &g_mus[segs++];
                m->pcm = pcm[fi] + start * 2; m->frames = len; m->tried = 1;
                m->id = (int)id; m->file = fi; m->prevId = fi == prevFile ? prevId : -1;
                g_songCount[fi]++;
                prevFile = fi; prevId = (int)id;
            }
        }
        line = next;
    }
    HeapFree(GetProcessHeap(), 0, t);
    g_musSegs = segs; g_songs = nf;
    g_musSongsReady = 1;
    return 0;
}

/* the segment the player can go on with without waiting for the game: every
   soundtrack position consistent with the game's commands must agree on it */
static int MusPredict(void) {
    if (!g_musSongsReady || !g_cands || g_musCur < 256) return -1;
    int id = -1, segF = -1;
    for (int c = 0; c < g_cands; c++) {
        int f = g_candF[c], i = g_candI[c];
        for (int k = 0; k <= g_musAhead && i >= 0; k++) i = SongNext(f, i);
        if (i < 0) return -1;                              /* this one ends here */
        int sid = g_mus[g_songFirst[f] + i].id;
        if (id >= 0 && sid != id) return -1;                /* they disagree: wait for the game */
        id = sid; if (segF < 0) segF = g_songFirst[f] + i;
    }
    const MusPiece* cur = &g_mus[g_musCur];               /* prefer going straight on in our file */
    int i = SongNext(cur->file, g_musCur - g_songFirst[cur->file]);
    if (i >= 0 && g_mus[g_songFirst[cur->file] + i].id == id) return g_songFirst[cur->file] + i;
    return segF;
}

/* a command from the game: advance the candidates; 0 if none follows it */
static int MusTrack(int id) {
    int n = 0;
    for (int c = 0; c < g_cands; c++) {
        int f = g_candF[c], i = SongNext(f, g_candI[c]);
        if (i >= 0 && g_mus[g_songFirst[f] + i].id == id && n < MUS_CANDS) { g_candF[n] = f; g_candI[n] = i; n++; }
    }
    g_cands = n;
    return n;
}
static void MusTrackStart(int id) {                       /* a song (re)starts with piece <id> */
    g_cands = 0; g_musAhead = 0;
    if (!g_musSongsReady) return;
    for (int pass = 0; pass < 2 && !g_cands; pass++)      /* soundtrack starts first, else anywhere */
        for (int f = 0; f < g_songs; f++)
            for (int i = 0; i < g_songCount[f] && g_cands < MUS_CANDS; i++)
                if (g_mus[g_songFirst[f] + i].id == id && (pass || i == 0)) { g_candF[g_cands] = f; g_candI[g_cands] = i; g_cands++; }
}

/* the segment to play for piece <id> after segment <cur> */
static int MusPick(int id, int cur) {
    if (g_musSongsReady) {
        if (cur >= 256 && cur + 1 < g_musSegs && g_mus[cur + 1].id == id && g_mus[cur + 1].file == g_mus[cur].file)
            return cur + 1;                                  /* the soundtrack goes on: same file */
        if (cur >= 0)
            for (int i = 256; i < g_musSegs; i++)            /* same two pieces in a soundtrack */
                if (g_mus[i].id == id && g_mus[i].prevId == g_mus[cur].id) return i;
        for (int i = 256; i < g_musSegs; i++)                /* a soundtrack starting with it */
            if (g_mus[i].id == id && g_mus[i].prevId < 0) return i;
        for (int i = 256; i < g_musSegs; i++)
            if (g_mus[i].id == id) return i;
    }
    MusLoad(id);
    return g_mus[id].pcm ? id : -1;
}

/* ---- DirectSound output thread ----------------------------------------- */
/* distance from b forward to a in our ring (its size is not a power of 2) */
static DWORD RingDist(DWORD a, DWORD b) { return a >= b ? a - b : a + MUS_BUF - b; }

static int MusCursors(DWORD* play, DWORD* wcur) {
    return ((long (__stdcall*)(void*, DWORD*, DWORD*))(*(void***)g_musBuf)[4])(g_musBuf, play, wcur) == 0;
}

/* render n frames of music into dst (under g_musLock); returns frames rendered
   (fewer when waiting at a piece end for the next command) */
static DWORD MusRender(short* dst, DWORD n, int paused) {
    DWORD done = 0;
    while (done < n) {
        if (paused || g_musCur < 0) { memset(dst + done * 2, 0, (n - done) * 4); g_musLast[0] = g_musLast[1] = 0; g_musStepLeft = 0; return n; }
        MusPiece* m = &g_mus[g_musCur];
        DWORD endAt = g_musNext >= 0 && g_musNextAt < m->frames ? g_musNextAt : m->frames;
        if (g_musCurPos >= endAt) {                              /* piece over (or cut by the game) */
            if (g_musNext >= 0) {
                int prev = g_musCur, seamless = endAt >= m->frames && g_mus[g_musNext].prevId == m->id;
                MusLog(endAt < m->frames ? "cut %02X -> %02X" : seamless ? "on %02X -> %02X" : "join %02X -> %02X",
                       m->id, g_mus[g_musNext].id);
                (void)prev;
                g_musCur = g_musNext; g_musNext = -1; g_musCurPos = 0; g_musWaiting = 0; g_musCurCmd = g_musNextCmd;
                if (g_musQn) {                                   /* already asked for: goes on after this one */
                    g_musNext = g_musQ[0]; g_musNextAt = g_mus[g_musCur].frames;
                    memmove(g_musQ, g_musQ + 1, --g_musQn * sizeof g_musQ[0]);
                }
                if (!seamless && g_mus[g_musCur].frames) {
                    for (int c = 0; c < 2; c++)
                        g_musStep[c] = g_musLast[c] - (g_mus[g_musCur].pcm[c] * g_musGain >> 8);
                    g_musStepLeft = MUS_SMOOTH;
                }
                continue;
            }
            int pr = MusPredict();
            if (pr >= 0) {                                       /* the soundtrack goes on by itself */
                g_musAhead++; g_musNext = pr; g_musNextAt = g_mus[g_musCur].frames; g_musNextCmd = g_musCurCmd;
                continue;
            }
            if (!g_musWaiting) { g_musWaiting = 1; g_musWaitStart = timeGetTime(); MusLog("wait after %02X", m->id, 0); }
            if (timeGetTime() - g_musWaitStart < MUS_WAIT_MS) return done;   /* wait for the next command */
            MusLog("end %02X (no next piece)", m->id, 0);
            g_musCur = -1; g_musWaiting = 0; g_cands = 0; g_musAhead = 0; g_musQn = 0; continue;               /* nothing came: music ended */
        }
        DWORD k = endAt - g_musCurPos;
        if (k > n - done) k = n - done;
        if (g_musGain == 256) memcpy(dst + done * 2, m->pcm + g_musCurPos * 2, k * 4);
        else {
            const short* sp = m->pcm + g_musCurPos * 2; short* dp = dst + done * 2;
            for (DWORD i = 0; i < k * 2; i++) {
                int v = sp[i] * g_musGain >> 8;
                dp[i] = (short)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
            }
        }
        short* dp = dst + done * 2;
        for (DWORD i = 0; i < k && g_musStepLeft > 0; i++, g_musStepLeft--) {
            for (int c = 0; c < 2; c++) {
                int v = dp[i * 2 + c] + g_musStep[c] * g_musStepLeft / MUS_SMOOTH;
                dp[i * 2 + c] = (short)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
            }
        }
        if (k) { g_musLast[0] = dp[(k - 1) * 2]; g_musLast[1] = dp[(k - 1) * 2 + 1]; }
        g_musCurPos += k; done += k;
    }
    return done;
}

static void MusWrite(DWORD pos, const short* src, DWORD frames) {
    void *p1, *p2; DWORD l1, l2;
    if (((long (__stdcall*)(void*, DWORD, DWORD, void**, DWORD*, void**, DWORD*, DWORD))(*(void***)g_musBuf)[11])
            (g_musBuf, pos, frames * 4, &p1, &l1, &p2, &l2, 0)) return;
    memcpy(p1, src, l1);
    if (p2) memcpy(p2, (const char*)src + l1, l2);
    ((long (__stdcall*)(void*, void*, DWORD, void*, DWORD))(*(void***)g_musBuf)[19])(g_musBuf, p1, l1, p2, l2);
}

static DWORD WINAPI MusThread(LPVOID unused) {
    (void)unused;
    static short tmp[MUS_RATE * 2];                             /* up to 1 s */
    timeBeginPeriod(1);
    for (;;) {
        Sleep(5);
        DWORD play, wcur;
        if (!MusCursors(&play, &wcur)) continue;
        EnterCriticalSection(&g_musLock);
        DWORD safeF = RingDist(wcur, play) / 4;
        if (!g_musPlayInit) { g_musLastPlay = play; g_musWritePos = wcur; g_musWrittenF = g_musPlayedF + safeF; g_musPlayInit = 1; }
        g_musPlayedF += RingDist(play, g_musLastPlay) / 4;
        g_musLastPlay = play;
        int paused = GetTickCount() - g_musGameAudioTick > 350;   /* game audio stopped: pause */
        static int wasPaused;
        if (paused != wasPaused) { wasPaused = paused; MusLog(paused ? "pause (game audio stopped)" : "resume", 0, 0); }
        LONGLONG ahead = g_musWrittenF - g_musPlayedF;
        {
            static DWORD lastLoop, minAheadMs = 9999, maxGap, lastReport;
            DWORD now = timeGetTime();
            if (lastLoop && now - lastLoop > maxGap) maxGap = now - lastLoop;
            lastLoop = now;
            DWORD am = ahead > 0 ? (DWORD)(ahead * 1000 / MUS_RATE) : 0;
            if (g_musCur >= 0 && am < minAheadMs) minAheadMs = am;
            if (now - lastReport > 5000) {
                MusLog("health: min queued %d ms, max thread gap %d ms", minAheadMs, maxGap);
                lastReport = now; minAheadMs = 9999; maxGap = 0;
            }
        }
        if (ahead < (LONGLONG)safeF && !g_musCutReq && !g_musStopReq) MusLog("UNDERRUN ahead %d ms", (int)(ahead * 1000 / MUS_RATE), 0);
        if (ahead < (LONGLONG)safeF || g_musCutReq || g_musStopReq) {
            /* underrun, cut or stop: restart writing right after DirectSound's write cursor,
               with a short fade of whatever was playing */
            DWORD at = (wcur + 4 * (MUS_RATE / 100)) % MUS_BUF;   /* +10 ms */
            if (g_musCutReq || g_musStopReq) {
                /* the sound CPU starts a piece 8-18 ms after its command and the game asks
                   for the next piece only when it has finished: starting ours a bit later
                   leaves every join a safety margin against game stalls */
                DWORD f = g_musCutReq && !g_musStopReq ? MUS_DELAY : MUS_FADE; memset(tmp, 0, f * 4); g_musLast[0] = g_musLast[1] = 0; g_musStepLeft = 0;
                if (g_musStopReq) { g_musCur = -1; g_musNext = -1; g_musQn = 0; }
                MusWrite(at, tmp, f);                               /* silence over the old tail */
                at = (at + f * 4) % MUS_BUF;
            }
            g_musWritePos = at;
            g_musWrittenF = g_musPlayedF + RingDist(at, play) / 4;
            g_musCutReq = g_musStopReq = 0;
            ahead = g_musWrittenF - g_musPlayedF;
        }
        if (ahead < (LONGLONG)MUS_LEAD) {
            DWORD want = (DWORD)(MUS_LEAD - ahead);
            DWORD got = MusRender(tmp, want, paused);
            if (got < want && g_musCur >= 0) {
                /* waiting at a piece end: if the queue gets thin, pad with a little silence */
                if (ahead + got < (LONGLONG)(MUS_RATE * 40 / 1000)) {
                    DWORD pad = MUS_RATE * 10 / 1000;
                    memset(tmp + got * 2, 0, pad * 4); got += pad;
                }
            }
            if (got) {
                if (g_musPcm) { DWORD nn; WriteFile(g_musPcm, tmp, got * 4, &nn, NULL); }
                MusWrite(g_musWritePos, tmp, got);
                g_musWritePos = (g_musWritePos + got * 4) % MUS_BUF;
                g_musWrittenF += got;
            }
        }
        LeaveCriticalSection(&g_musLock);
    }
    return 0;
}

static int MusStart(void) {
    if (g_musBuf) return 1;
    if (!g_musDS) return 0;
    WAVEFORMATEX wf = { WAVE_FORMAT_PCM, 2, MUS_RATE, MUS_RATE * 4, 4, 16, 0 };
    struct { DWORD size, flags, bytes, reserved; WAVEFORMATEX* fmt; } desc =
        { sizeof desc, 0x10000 /* GETCURRENTPOSITION2 */ | 0x8000 /* GLOBALFOCUS */, MUS_BUF, 0, &wf };
    void* buf = NULL;
    if (((long (__stdcall*)(void*, void*, void**, void*))(*(void***)g_musDS)[3])(g_musDS, &desc, &buf, NULL) || !buf) {
        g_musOn = 0; return 0;
    }
    g_musBuf = (void**)buf;
    void *p1, *p2; DWORD l1, l2;                                 /* start silent */
    if (!((long (__stdcall*)(void*, DWORD, DWORD, void**, DWORD*, void**, DWORD*, DWORD))(*(void***)g_musBuf)[11])
            (g_musBuf, 0, MUS_BUF, &p1, &l1, &p2, &l2, 0)) {
        memset(p1, 0, l1); if (p2) memset(p2, 0, l2);
        ((long (__stdcall*)(void*, void*, DWORD, void*, DWORD))(*(void***)g_musBuf)[19])(g_musBuf, p1, l1, p2, l2);
    }
    ((long (__stdcall*)(void*, DWORD, DWORD, DWORD))(*(void***)g_musBuf)[12])(g_musBuf, 0, 0, 1 /* DSBPLAY_LOOPING */);
    CreateThread(NULL, 0, MusThread, NULL, 0, NULL);
    return 1;
}

/* ---- command filter ------------------------------------------------------ */
static void MusPlay(int id) {
    LONGLONG pos = g_musGamePos ? g_musGamePos() : 0;
    EnterCriticalSection(&g_musLock);
    int inSong = g_cands && MusTrack(id);
    if (inSong && g_musAhead > 0) {                      /* the player is already there */
        g_musAhead--;
        MusLog("game: %02X (player %d pieces ahead)", id, g_musAhead + 1);
        LeaveCriticalSection(&g_musLock);
        return;
    }
    int seg = MusPick(id, g_musQn ? g_musQ[g_musQn - 1] : g_musNext >= 0 ? g_musNext : g_musCur);
    if (seg < 0) { LeaveCriticalSection(&g_musLock); return; }
    if (!inSong && g_musAhead > 0) {                     /* the game left the soundtrack: cut now */
        MusTrackStart(id);
        MusLog("start %02X (game left the soundtrack, segment %d)", id, seg);
        g_musCur = seg; g_musCurPos = 0; g_musNext = -1; g_musQn = 0; g_musCutReq = 1; g_musCurCmd = pos;
        g_musWaiting = 0;
        LeaveCriticalSection(&g_musLock);
        return;
    }
    if (inSong && g_musCur >= 0) {
        /* the next piece of the soundtrack: played when the current one (and those
           already asked for) end. Never cut short: after a pause or a hitch the game
           sometimes asks for many pieces at once, the music just goes on. */
        if (g_musNext < 0) { g_musNext = seg; g_musNextAt = g_mus[g_musCur].frames; g_musNextCmd = pos; }
        else if (g_musQn < MUS_QMAX) g_musQ[g_musQn++] = seg;
        MusLog("next %02X (queued %d)", id, g_musQn);
        g_musWaiting = 0;
        LeaveCriticalSection(&g_musLock);
        return;
    }
    if (!inSong) MusTrackStart(id);
    if (g_musCur >= 0 && g_musGamePos && pos >= g_musCurCmd) {
        /* the next piece starts where the game asked for it inside the current one
           (time between the two commands, in the sound CPU's own audio): at the end
           when it asks at about the end (join), earlier when it cuts the piece short
           on purpose, as the sound CPU did (else the tail repeats a syllable) */
        DWORD len = g_mus[g_musCur].frames;
        unsigned long long off = (unsigned long long)(pos - g_musCurCmd) * MUS_RATE / 20833u;
        DWORD at = off + MUS_RATE * 60 / 1000 >= len ? len : (DWORD)off;
        if (at < g_musCurPos) at = g_musCurPos;           /* already written past it (game stall) */
        g_musNext = seg; g_musNextAt = at; g_musNextCmd = pos;
        MusLog("next %02X, %d ms before the end", id, (int)(((long long)len - (long long)off) * 1000 / (long long)MUS_RATE));
    } else {
        MusLog(seg >= 256 ? "start %02X (soundtrack segment %d)" : "start %02X (single piece %d)", id, seg);
        g_musCur = seg; g_musCurPos = 0; g_musNext = -1; g_musQn = 0; g_musCutReq = 1; g_musCurCmd = pos;
    }
    g_musWaiting = 0;
    LeaveCriticalSection(&g_musLock);
}

static void MusStop(void) {
    EnterCriticalSection(&g_musLock);
    g_cands = 0; g_musAhead = 0; g_musQn = 0;
    if (g_musCur >= 0 || g_musNext >= 0) { g_musStopReq = 1; MusLog("stop", 0, 0); }
    LeaveCriticalSection(&g_musLock);
}

/* Feed every byte the 68020 sends to the sound CPU; fwd() passes it on.
   The game writes sound commands from two places, and now and then one command
   lands in the middle of another (e.g. "26 5D 08 FC 86 69 | 41 10 6A | 20 38 ..."),
   so counting message lengths can lose track. A music piece on channel 0 is
   therefore recognised by its shape anywhere in the stream:
       20 id FF p1 80 | vol p4
   its volume byte goes to the sound CPU as 0 (it keeps the timing: the game waits
   for channel 0 to finish before the next piece) and our player plays it.
   Lengths are still counted, only to see "stop channel 0" (C0) and FF FF FF FF. */
static unsigned char g_musWin[5];          /* last 5 bytes, oldest first */
static int g_musPend = -1;                 /* play seen, waiting for its last byte */
static int g_musMsgLen, g_musFFRun;        /* bytes left of the current message (length count) */
static int MusMsgLen(unsigned b) {
    switch (b & 0xF0) {
    case 0x20: return 7;                                 /* play: ch, id, 5 params */
    case 0x40: case 0x60: case 0x80: return 3;           /* 2-byte parameter updates */
    default: return 1;                                   /* stop (Cx), FF and the rest */
    }
}
static int MusHave(int id) {
    MusLoad(id);
    if (g_mus[id].pcm) return 1;
    for (int i = 256; g_musSongsReady && i < g_musSegs; i++) if (g_mus[i].id == id) return 1;
    return 0;
}
static void MusPush(unsigned b) { memmove(g_musWin, g_musWin + 1, 4); g_musWin[4] = (unsigned char)b; }
static void MusFeed(unsigned b, void (*fwd)(unsigned)) {
    b &= 0xFF;
    if (!g_musOn) { fwd(b); return; }
    if (g_musPend >= 0) {                                /* last byte of a music play */
        int id = g_musPend;
        g_musPend = -1; fwd(b); MusPush(b);
        g_musMsgLen = 0;                                 /* lengths are in step again after it */
        MusPlay(id);
        return;
    }
    if (g_musWin[0] == 0x20 && g_musWin[2] == 0xFF && g_musWin[4] == 0x80 && MusHave(g_musWin[1]) && MusStart()) {
        g_musPend = g_musWin[1];
        fwd(0); MusPush(b);                              /* volume 0 on the sound CPU */
        return;
    }
    if (g_musMsgLen > 0) g_musMsgLen--;
    else {
        int need = MusMsgLen(b);
        if (b == 0xFF) { if (++g_musFFRun == 4) MusStop(); } else g_musFFRun = 0;
        if (b == 0xC0) MusStop();
        g_musMsgLen = need - 1;
    }
    fwd(b); MusPush(b);
}

static void MusInit(const char* ini) {
    char* p;
    InitializeCriticalSection(&g_musLock);
    if (!GetPrivateProfileIntA("Audio", "ExternalMusic", 1, ini)) return;
    int vol = GetPrivateProfileIntA("Audio", "MusicVolume", 100, ini);   /* percent */
    if (vol < 0) vol = 0;
    if (vol > 200) vol = 200;
    g_musGain = vol * 256 / 100;
    GetModuleFileNameA(NULL, g_musDir, MAX_PATH);
    p = strrchr(g_musDir, '\\'); strcpy(p ? p + 1 : g_musDir, "musica");
    DWORD a = GetFileAttributesA(g_musDir);
    g_musOn = a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
    g_musGameAudioTick = GetTickCount();
    char lp[MAX_PATH];
    if (GetEnvironmentVariableA("RB_MUSLOG", lp, sizeof lp)) {
        g_musLog = CreateFileA(lp, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
        if (g_musLog == INVALID_HANDLE_VALUE) g_musLog = NULL;
    }
    if (GetEnvironmentVariableA("RB_MUSPCM", lp, sizeof lp)) {
        g_musPcm = CreateFileA(lp, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
        if (g_musPcm == INVALID_HANDLE_VALUE) g_musPcm = NULL;
    }
    if (g_musOn && GetPrivateProfileIntA("Audio", "WholeTracks", 1, ini))
        CloseHandle(CreateThread(NULL, 0, MusLoadSongs, NULL, 0, NULL));
}
