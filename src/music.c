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
static int g_musGain = 410;               /* music gain, 256 = as extracted (100 % = 410, see MusInit) */
static volatile int g_musChanVol = 0x7C;  /* the game's volume for the music channel (0x7C = normal) */
static LONGLONG (*g_musGamePos)(void);    /* sound CPU audio position now (set by dsound_proxy.c) */
/* joins: the pieces were cut at the bar line, so the waveform jumps there (a click).
   The jump is taken out over the first MUS_SMOOTH frames of the next piece. */
#define MUS_SMOOTH ((int)(MUS_RATE * 6 / 1000))
static int g_musLast[2];                  /* last sample written (after volume) */
static int g_musStep[2], g_musStepLeft;   /* jump still being taken out */

/* ---- loading ---------------------------------------------------------- */
#include "flac.c"

/* FLAC frames -> 16-bit mono/stereo */
typedef struct { short* out; DWORD n, cap; int ch; } MusFlacSink;
static void MusFlacFrame(void* user, int* const* c, int nch, int block, int bps) {
    MusFlacSink* s = (MusFlacSink*)user;
    int oc = nch >= 2 ? 2 : 1;
    if (s->n + block > s->cap) {
        DWORD cap = (s->n + block) * 2 + 65536;
        short* nb = s->out ? (short*)HeapReAlloc(GetProcessHeap(), 0, s->out, cap * oc * 2)
                           : (short*)HeapAlloc(GetProcessHeap(), 0, cap * oc * 2);
        if (!nb) return;
        s->out = nb; s->cap = cap;
    }
    for (int i = 0; i < block; i++)
        for (int k = 0; k < oc; k++) {
            int v = c[k][i];
            v = bps > 16 ? v >> (bps - 16) : v << (16 - bps);
            s->out[(s->n + i) * oc + k] = (short)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
    s->n += block; s->ch = oc;
}

/* read a WAV (PCM 8/16/24/32 bit or float) or FLAC file into 48 kHz stereo;
   trim = drop the silence at both ends */
static short* MusDecode(const char* path, int trim, DWORD* outFrames) {
    *outFrames = 0;
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return NULL;
    DWORD size = GetFileSize(f, NULL), n;
    unsigned char* d = (unsigned char*)HeapAlloc(GetProcessHeap(), 0, size ? size : 1);
    if (!d || !ReadFile(f, d, size, &n, NULL) || n != size) { CloseHandle(f); if (d) HeapFree(GetProcessHeap(), 0, d); return NULL; }
    CloseHandle(f);
    /* walk RIFF chunks */
    int ch = 0, bits = 0, tag = 1; DWORD rate = 0; unsigned char* data = NULL; DWORD dlen = 0;
    short* conv = NULL;                              /* FLAC or 24/32-bit WAV converted to 16 bit */
    if (size >= 12 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WAVE", 4)) {
        for (DWORD o = 12; o + 8 <= size; ) {
            DWORD cl = *(DWORD*)(d + o + 4);
            if (!memcmp(d + o, "fmt ", 4) && cl >= 16) {
                tag = *(WORD*)(d + o + 8);
                if (tag == 0xFFFE && cl >= 40) tag = *(WORD*)(d + o + 8 + 24);   /* WAVE_FORMAT_EXTENSIBLE */
                ch = *(WORD*)(d + o + 10); rate = *(DWORD*)(d + o + 12); bits = *(WORD*)(d + o + 22);
            } else if (!memcmp(d + o, "data", 4)) { data = d + o + 8; dlen = cl; if (o + 8 + dlen > size) dlen = size - o - 8; }
            o += 8 + cl + (cl & 1);
        }
        if (data && ch >= 1 && ch <= 8 && (bits == 24 || bits == 32 || ch > 2)) {
            int bpsm = bits / 8, oc = ch >= 2 ? 2 : 1;
            DWORD nf = dlen / (ch * bpsm);
            conv = (short*)HeapAlloc(GetProcessHeap(), 0, (nf ? nf : 1) * oc * 2);
            if (conv) {
                for (DWORD i = 0; i < nf; i++)
                    for (int k = 0; k < oc; k++) {
                        const unsigned char* q = data + (i * ch + k) * bpsm;
                        int v;
                        if (bits == 8) v = (q[0] - 128) << 8;
                        else if (bits == 16) v = *(const short*)q;
                        else if (bits == 24) v = (signed char)q[2] << 8 | q[1];
                        else if (tag == 3) { float x = *(const float*)q * 32768.0f; v = x > 32767 ? 32767 : x < -32768 ? -32768 : (int)x; }
                        else v = *(const int*)q >> 16;
                        conv[i * oc + k] = (short)v;
                    }
                data = (unsigned char*)conv; dlen = nf * oc * 2; ch = oc; bits = 16;
            }
        }
    } else if (size >= 4 && !memcmp(d, "fLaC", 4)) {
        MusFlacSink sk = { 0 }; FlacInfo fi;
        FlacDecode(d, size, &fi, MusFlacFrame, &sk);
        if (sk.n) { conv = sk.out; data = (unsigned char*)conv; dlen = sk.n * sk.ch * 2; ch = sk.ch; bits = 16; rate = fi.rate; }
        else if (sk.out) HeapFree(GetProcessHeap(), 0, sk.out);
    }
    if (!data || (ch != 1 && ch != 2) || (bits != 8 && bits != 16) || rate < 4000) {
        if (conv) HeapFree(GetProcessHeap(), 0, conv);
        HeapFree(GetProcessHeap(), 0, d); return NULL;
    }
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
        } else {                                       /* windowed sinc (cut-off scaled when going down) */
            double fc = rate > MUS_RATE ? (double)MUS_RATE / rate : 1.0;
            int hw = (int)(16 / fc);                   /* half width in input samples */
            int tn = hw * 64 * 2 + 1;                  /* kernel table, 1/64 sample steps */
            float* kt = (float*)HeapAlloc(GetProcessHeap(), 0, tn * sizeof(float));
            if (kt) {
                for (int i = 0; i < tn; i++) {
                    double u = (i - hw * 64) / 64.0, x = 3.14159265358979 * fc * u;
                    double sn = u == 0 ? 1 : sin(x) / x, w = u / hw;
                    kt[i] = (float)(fc * sn * (0.42 + 0.5 * cos(3.14159265358979 * w) + 0.08 * cos(2 * 3.14159265358979 * w)));
                }
                for (DWORD j = 0; j < outF; j++) {
                    double t = first + (double)j * rate / MUS_RATE;
                    long i0 = (long)t - hw + 1, i1 = (long)t + hw;
                    float acc[2] = { 0, 0 };
                    for (long i = i0; i <= i1; i++) {
                        if (i < (long)first || i >= (long)last) continue;
                        int ti = (int)((t - i) * 64 + 0.5) + hw * 64;
                        if (ti < 0 || ti >= tn) continue;
                        acc[0] += kt[ti] * SMP(i, 0); acc[1] += kt[ti] * SMP(i, 1);
                    }
                    for (int c = 0; c < 2; c++)
                        out[j * 2 + c] = (short)(acc[c] > 32767 ? 32767 : acc[c] < -32768 ? -32768 : acc[c]);
                }
                HeapFree(GetProcessHeap(), 0, kt);
            } else memset(out, 0, outF * 4);
        }
        *outFrames = outF;
    }
    #undef SMP
    if (conv) HeapFree(GetProcessHeap(), 0, conv);
    HeapFree(GetProcessHeap(), 0, d);
    return out;
}

static void MusLoad(int id) {                       /* single piece snd_XX.wav */
    MusPiece* m = &g_mus[id];
    if (m->tried) return;
    m->tried = 1; m->id = id; m->prevId = -1; m->file = -1;
    char path[MAX_PATH];
    wsprintfA(path, "%s\\snd_%02X.wav", g_musDir, id);
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) wsprintfA(path, "%s\\snd_%02X.flac", g_musDir, id);
    m->pcm = MusDecode(path, 1, &m->frames);
}

/* Whole soundtracks: musica\brani.txt lists, for every piece of every soundtrack
   file, "file id start frames" (48 kHz frames). Pieces that follow each other in
   the file are played straight on from the file: no join at all. */
/* ---- replacing a soundtrack with a better recording -----------------------
   musica\sostituzioni\<name>.wav (name as in brano_<name>.wav, e.g. gara_diavola)
   is aligned at start-up to the soundtrack built from the game's own pieces:
   where it starts, its speed, and where every piece falls in it; then it is
   brought to the same loudness and played instead. The result is written to
   musica\sostituzioni\risultato.txt. */

/* mono, 8 kHz, 150 Hz - 4 kHz: enough to recognise the music, cheap to compare */
static float* MusBand8k(const short* x, DWORD n, DWORD* outN) {
    DWORD m = n / 6;
    float* y = (float*)HeapAlloc(GetProcessHeap(), 0, (m ? m : 1) * sizeof(float));
    if (!y) { *outN = 0; return NULL; }
    float prevIn = 0, prevOut = 0;
    const float a = 0.8946f;                                  /* one-pole high-pass at 150 Hz */
    for (DWORD i = 0; i < m; i++) {
        int sum = 0;
        for (int k = 0; k < 6; k++) sum += x[(i * 6 + k) * 2] + x[(i * 6 + k) * 2 + 1];
        float v = sum / 12.0f;
        prevOut = a * (prevOut + v - prevIn); prevIn = v;
        y[i] = prevOut;
    }
    *outN = m;
    return y;
}
/* note onsets, 100 per second */
static float* MusOnsets(const float* b, DWORD n, DWORD* outN) {
    DWORD m = n / 80;
    float* e = (float*)HeapAlloc(GetProcessHeap(), 0, (m ? m : 1) * sizeof(float));
    if (!e) { *outN = 0; return NULL; }
    float last = 0;
    for (DWORD i = 0; i < m; i++) {
        float s = 0;
        for (int k = 0; k < 80; k++) s += fabsf(b[i * 80 + k]);
        float l = logf(s / 80 + 1);
        e[i] = i && l > last ? l - last : 0; last = l;
    }
    *outN = m;
    return e;
}
/* best normalised match of q[0..qn) inside x[lo..hi] (start positions) */
static long MusMatch(const float* q, long qn, const float* x, long xn, long lo, long hi, float* score) {
    double qq = 0; for (long i = 0; i < qn; i++) qq += (double)q[i] * q[i];
    long best = lo; double bs = -2;
    if (lo < 0) lo = 0;
    if (hi > xn - qn) hi = xn - qn;
    for (long p = lo; p <= hi; p++) {
        double c = 0, xx = 0;
        for (long i = 0; i < qn; i++) { c += (double)q[i] * x[p + i]; xx += (double)x[p + i] * x[p + i]; }
        double r = c / sqrt(qq * xx + 1e-9);
        if (r > bs) { bs = r; best = p; }
    }
    *score = (float)bs;
    return best;
}

/* Names in two languages. The DLL reads either; what it creates follows the
   launcher language (the pizza names stay Italian, the game is set in Italy). */
static const char* const kSongIt[7] = { "gara_diavola", "gara_capricciosa", "menu", "selezione", "titoli", "finale", "breve" };
static const char* const kSongEn[7] = { "race_diavola", "race_capricciosa", "menu", "selection", "titles", "ending", "short" };
static int MusSongIndex(const char* nm) {      /* "gara_diavola", "race_diavola", ... -> 0..6 */
    if (!lstrcmpiA(nm, "gara_margherita")) return 1;   /* folders extracted before 2026-11-26 */
    for (int i = 0; i < 7; i++) if (!lstrcmpiA(nm, kSongIt[i]) || !lstrcmpiA(nm, kSongEn[i])) return i;
    return -1;
}
static char g_musRepDir[MAX_PATH];             /* the replacements folder in use */

static void MusReport(const char* line) {
    char path[MAX_PATH]; DWORD n;
    wsprintfA(path, "%s\\%s", g_musRepDir, g_lang ? "result.txt" : "risultato.txt");
    HANDLE f = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    WriteFile(f, line, lstrlenA(line), &n, NULL); WriteFile(f, "\r\n", 2, &n, NULL);
    CloseHandle(f);

}

/* The recording has the soundtrack's sections in another order, or not all of them
   (recordings are often edited, or loop differently): every piece is looked for
   anywhere in it. A piece that follows the previous one in the recording too is
   taken straight on (no join); a piece the recording does not have stays the
   game's own. Returns the new pcm, or NULL when fewer than half the pieces are found. */
static short* MusReplacePieces(int fi, const short* ref, DWORD refN, const short* rp, DWORD repN,
                               const float* rb, const float* pb, DWORD pbN,
                               const float* re, const float* pe, DWORD peN, const char* name) {
    int cnt = g_songCount[fi], found = 0, joined = 0;
    long* src = (long*)HeapAlloc(GetProcessHeap(), 0, (cnt + 1) * sizeof(long));   /* 8 kHz position, -1 = game's own */
    char* cont = (char*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cnt + 1);
    float* pc = (float*)HeapAlloc(GetProcessHeap(), 0, (peN + 1) * sizeof(float));
    short* out = NULL;
    char line[300];
    if (!src || !cont || !pc) goto fail;
    for (int k = 0; k < cnt; k++) {
        const MusPiece* m = &g_mus[g_songFirst[fi] + k];
        long s8 = (long)((m->pcm - ref) / 2) / 6, len8 = (long)(m->frames / 6);
        long qn = len8 < 4000 ? len8 : 4000;
        float r;
        src[k] = -1;
        if (qn < 800) continue;
        if (k && src[k - 1] >= 0) {                          /* right after the previous one? */
            long g = src[k - 1] + (long)(g_mus[g_songFirst[fi] + k - 1].frames / 6);
            long p = MusMatch(rb + s8, qn, pb, pbN, g - 64, g + 64, &r);
            if (r >= 0.3f) { src[k] = p; cont[k] = 1; found++; joined++; continue; }
        }
        for (int j = 0; j < k && src[k] < 0; j++)            /* the same piece was found already */
            if (g_mus[g_songFirst[fi] + j].id == m->id && src[j] >= 0) src[k] = src[j];
        if (src[k] >= 0) { found++; continue; }
        /* anywhere: candidates from the note onsets, then the waveform around each */
        long es = s8 / 80, el = len8 / 80 > 300 ? 300 : len8 / 80;
        if (el < 50) continue;
        double qq = 0; for (long i = 0; i < el; i++) qq += (double)re[es + i] * re[es + i];
        for (long d = 0; d + el <= (long)peN; d++) {
            double c = 0, xx = 0;
            for (long i = 0; i < el; i++) { c += (double)re[es + i] * pe[d + i]; xx += (double)pe[d + i] * pe[d + i]; }
            pc[d] = (float)(c / sqrt(qq * xx + 1e-9));
        }
        float best = 0; long bp = -1;
        for (int cand = 0; cand < 6; cand++) {
            long cm = -1; float cv = -2;
            for (long d = 0; d + el <= (long)peN; d++) if (pc[d] > cv) { cv = pc[d]; cm = d; }
            if (cm < 0 || cv < 0.2f) break;
            for (long d = cm - 50; d <= cm + 50; d++) if (d >= 0 && d < (long)peN) pc[d] = -2;   /* next candidate elsewhere */
            long p = MusMatch(rb + s8, qn, pb, pbN, cm * 80 - 240, cm * 80 + 240, &r);
            if (r > best) { best = r; bp = p; }
        }
        if (best >= 0.35f) { src[k] = bp; found++; }
    }
    if (found * 2 < cnt) goto fail;
    {
        /* lengths: up to the next piece when it follows in the recording too */
        DWORD total = 0;
        DWORD* len = (DWORD*)HeapAlloc(GetProcessHeap(), 0, (cnt + 1) * sizeof(DWORD));
        if (!len) goto fail;
        for (int k = 0; k < cnt; k++) {
            len[k] = g_mus[g_songFirst[fi] + k].frames;
            if (k + 1 < cnt && cont[k + 1]) len[k] = (DWORD)((src[k + 1] - src[k]) * 6);
            if (src[k] >= 0 && (DWORD)(src[k] * 6) + len[k] > repN) len[k] = repN > (DWORD)(src[k] * 6) ? repN - (DWORD)(src[k] * 6) : 1;
            total += len[k];
        }
        /* loudness of the recording's pieces against the game's */
        double er = 0, ep = 0; int peak = 1; DWORD nr = 0, np = 0;
        for (int k = 0; k < cnt; k++) {
            if (src[k] < 0) continue;
            const MusPiece* m = &g_mus[g_songFirst[fi] + k];
            for (DWORD i = 0; i < m->frames * 2; i += 7) { er += (double)m->pcm[i] * m->pcm[i]; nr++; }
            for (DWORD i = 0; i < len[k] * 2; i += 7) { int v = rp[src[k] * 12 + i]; ep += (double)v * v; np++; if (abs(v) > peak) peak = abs(v); }
        }
        double gain = sqrt((er / (nr + 1)) / (ep / (np + 1) + 1));
        if (gain * peak > 32767) gain = 32767.0 / peak;
        out = (short*)HeapAlloc(GetProcessHeap(), 0, total * 4 + 4);
        if (!out) { HeapFree(GetProcessHeap(), 0, len); goto fail; }
        DWORD o = 0;
        for (int k = 0; k < cnt; k++) {
            MusPiece* m = &g_mus[g_songFirst[fi] + k];
            const short* from = m->pcm;                      /* read before it is moved */
            short* dst = out + o * 2;
            for (DWORD i = 0; i < len[k] * 2; i++) {
                double v = src[k] >= 0 ? rp[src[k] * 12 + i] * gain : (i < m->frames * 2 ? from[i] : 0);
                dst[i] = (short)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
            }
            if (o && !cont[k]) {                             /* a real join: take the waveform jump out (6 ms) */
                for (int c = 0; c < 2; c++) {
                    int step = out[(o - 1) * 2 + c] - dst[c];
                    for (int i = 0; i < 288 && i < (int)len[k]; i++) {
                        int v = dst[i * 2 + c] + step * (288 - i) / 288;
                        dst[i * 2 + c] = (short)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
                    }
                }
            }
            m->pcm = dst; m->frames = len[k];
            o += len[k];
        }
        HeapFree(GetProcessHeap(), 0, len);
        wsprintfA(line, "%s: OK con struttura diversa / OK with a different structure: %d pezzi su %d dalla registrazione / pieces of %d "
                  "from the recording (%d di seguito / in a row), %d dal gioco / from the game, volume x%d.%02d",
                  name, found, cnt, cnt, joined, cnt - found, (int)gain, (int)(gain * 100) % 100);
        MusReport(line);
    }
    HeapFree(GetProcessHeap(), 0, src); HeapFree(GetProcessHeap(), 0, cont); HeapFree(GetProcessHeap(), 0, pc);
    return out;
fail:
    if (src) HeapFree(GetProcessHeap(), 0, src);
    if (cont) HeapFree(GetProcessHeap(), 0, cont);
    if (pc) HeapFree(GetProcessHeap(), 0, pc);
    return NULL;
}

/* returns the new pcm (the segments of file fi now point into it), or NULL */
static short* MusReplace(int fi, const short* ref, DWORD refN, const char* path, const char* name) {
    char line[400];
    DWORD repN; short* rp = MusDecode(path, 0, &repN);
    if (!rp) {
        wsprintfA(line, "%s: file non letto, serve un WAV o un FLAC / file not read, a WAV or FLAC file is needed", name);
        MusReport(line); return NULL;
    }
    DWORD rbN, pbN, reN, peN;
    float *rb = MusBand8k(ref, refN, &rbN), *pb = MusBand8k(rp, repN, &pbN);
    float *re = rb ? MusOnsets(rb, rbN, &reN) : NULL, *pe = pb ? MusOnsets(pb, pbN, &peN) : NULL;
    short* out = NULL;
    int cnt = g_songCount[fi], good = 0;
    long* pos = (long*)HeapAlloc(GetProcessHeap(), 0, (cnt + 1) * sizeof(long));
    long* st = (long*)HeapAlloc(GetProcessHeap(), 0, (cnt + 1) * sizeof(long));
    float* sc = (float*)HeapAlloc(GetProcessHeap(), 0, (cnt + 1) * sizeof(float));
    if (!re || !pe || !pos || !st || !sc || reN < 300 || peN < 300) {
        wsprintfA(line, "%s: registrazione troppo corta o memoria insufficiente / recording too short or out of memory", name);
        MusReport(line); goto done;
    }
    {
        /* 1. where the music starts in the recording. The soundtracks repeat whole
              sections, so a short stretch can match in the wrong place: the whole
              song is compared (onsets smoothed to 200 ms, 50 per second, so a small
              speed difference does not matter), then 20 s are matched precisely near it */
        long t0 = reN > 2500 ? 500 : 0, L = (long)reN - t0 < 2000 ? (long)reN - t0 : 2000;
        long lag = 0;
        {
            long rn = reN / 2, pn = peN / 2;
            float* rs = (float*)HeapAlloc(GetProcessHeap(), 0, (rn + pn + 2) * sizeof(float));
            if (rs) {
                float* ps = rs + rn + 1;
                for (long i = 0; i < rn; i++) { float a = 0; for (long k = -10; k < 10; k++) { long j = 2 * i + k; if (j >= 0 && j < (long)reN) a += re[j]; } rs[i] = a; }
                for (long i = 0; i < pn; i++) { float a = 0; for (long k = -10; k < 10; k++) { long j = 2 * i + k; if (j >= 0 && j < (long)peN) a += pe[j]; } ps[i] = a; }
                double best = -2;
                for (long d = -rn / 4; d < pn - rn / 4; d++) {      /* recording time = ours + d */
                    long a = d < 0 ? -d : 0, b = rn; if (b + d > pn) b = pn - d;
                    if (b - a < rn / 2) continue;                     /* at least half the song in common */
                    double c = 0, xx = 0, yy = 0;
                    for (long i = a; i < b; i++) { c += rs[i] * ps[i + d]; xx += rs[i] * rs[i]; yy += ps[i + d] * ps[i + d]; }
                    double r = c / sqrt(xx * yy + 1e-9);
                    if (r > best) { best = r; lag = d * 2; }
                }
                HeapFree(GetProcessHeap(), 0, rs);
            }
        }
        float r0; long m0 = MusMatch(re + t0, L, pe, peN, t0 + lag - 50, t0 + lag + 50, &r0);
        /* 2. its speed: the same at 60 % of the song */
        double ratio = 1.0;
        long t1 = (long)(reN * 0.6);
        if (t1 > t0 + 1500 && t1 + 1000 < (long)reN) {
            long g = m0 + (t1 - t0), w = (t1 - t0) * 4 / 100 + 20;
            float r1; long m1 = MusMatch(re + t1, 1000, pe, peN, g - w, g + w, &r1);
            if (r1 > 0.3f) ratio = (double)(m1 - m0) / (t1 - t0);
        }
        /* 3. every piece, to the 8 kHz sample */
        for (int k = 0; k < cnt; k++) {
            const MusPiece* m = &g_mus[g_songFirst[fi] + k];
            st[k] = (long)((m->pcm - ref) / 2) / 6;                 /* 8 kHz position in ours */
            long qn = m->frames / 6 < 4000 ? (long)(m->frames / 6) : 4000;
            long g = m0 * 80 + (long)((st[k] - t0 * 80) * ratio);
            if (qn < 800) { pos[k] = g; sc[k] = 0; continue; }
            pos[k] = MusMatch(rb + st[k], qn, pb, pbN, g - 800, g + 800, &sc[k]);
            if (sc[k] >= 0.35f) good++;
            MusLog("align: piece at %d ms -> %d ms in the recording", (int)(st[k] / 8), (int)(pos[k] / 8));
        }
        if (good < 2 || good * 2 < cnt) {
            /* it does not follow the game from start to end: look for every piece in it */
            out = MusReplacePieces(fi, ref, refN, rp, repN, rb, pb, pbN, re, pe, peN, name);
            if (!out) {
                wsprintfA(line, "%s: NON allineato, trovati solo %d pezzi su %d: e' davvero lo stesso brano? / NOT aligned, "
                          "only %d of %d pieces found: is it really the same soundtrack?", name, good, cnt, good, cnt);
                MusReport(line);
            }
            goto done;
        }
        /* pieces not recognised: from their neighbours */
        for (int k = 0; k < cnt; k++) {
            if (sc[k] >= 0.35f) continue;
            int a = k - 1, b = k + 1;
            while (a >= 0 && sc[a] < 0.35f) a--;
            while (b < cnt && sc[b] < 0.35f) b++;
            if (a >= 0 && b < cnt) pos[k] = pos[a] + (long)((double)(pos[b] - pos[a]) * (st[k] - st[a]) / (st[b] - st[a]));
            else if (a >= 0) pos[k] = pos[a] + (long)((st[k] - st[a]) * ratio);
            else pos[k] = pos[b] - (long)((st[b] - st[k]) * ratio);
        }
        /* 4. cut, loudness, segments */
        long a48 = pos[0] * 6; if (a48 < 0) a48 = 0;
        long lastLen = (long)g_mus[g_songFirst[fi] + cnt - 1].frames;
        long b48 = pos[cnt - 1] * 6 + (long)(lastLen * ratio);
        if (b48 > (long)repN) b48 = repN;
        if (b48 <= a48) { wsprintfA(line, "%s: NON allineato / NOT aligned", name); MusReport(line); goto done; }
        double er = 0, ep = 0; int peak = 1;
        for (DWORD i = 0; i < refN * 2; i += 7) er += (double)ref[i] * ref[i];
        for (long i = a48 * 2; i < b48 * 2; i += 7) { ep += (double)rp[i] * rp[i]; if (abs(rp[i]) > peak) peak = abs(rp[i]); }
        double gain = sqrt((er / (refN * 2 / 7 + 1)) / (ep / ((b48 - a48) * 2 / 7 + 1) + 1));
        if (gain * peak > 32767) gain = 32767.0 / peak;
        out = (short*)HeapAlloc(GetProcessHeap(), 0, (b48 - a48) * 4);
        if (!out) goto done;
        for (long i = 0; i < (b48 - a48) * 2; i++) {
            double v = rp[a48 * 2 + i] * gain;
            out[i] = (short)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
        for (int k = 0; k < cnt; k++) {
            MusPiece* m = &g_mus[g_songFirst[fi] + k];
            long s48 = pos[k] * 6 - a48, e48 = k + 1 < cnt ? pos[k + 1] * 6 - a48 : b48 - a48;
            if (s48 < 0) s48 = 0;
            if (e48 <= s48) e48 = s48 + 1;
            m->pcm = out + s48 * 2; m->frames = (DWORD)(e48 - s48);
        }
        int sp = (int)((ratio - 1) * 10000 + (ratio >= 1 ? 0.5 : -0.5));
        wsprintfA(line, "%s: OK, %d pezzi su %d riconosciuti / pieces recognised, inizio / start %d ms, velocita' / speed %s%d.%02d %%, "
                  "volume x%d.%02d", name, good, cnt, (int)(a48 / 48), sp < 0 ? "-" : "+", abs(sp) / 100, abs(sp) % 100,
                  (int)gain, (int)(gain * 100) % 100);
        MusReport(line);
    }
done:
    if (rp) HeapFree(GetProcessHeap(), 0, rp);
    if (rb) HeapFree(GetProcessHeap(), 0, rb);
    if (pb) HeapFree(GetProcessHeap(), 0, pb);
    if (re) HeapFree(GetProcessHeap(), 0, re);
    if (pe) HeapFree(GetProcessHeap(), 0, pe);
    if (pos) HeapFree(GetProcessHeap(), 0, pos);
    if (st) HeapFree(GetProcessHeap(), 0, st);
    if (sc) HeapFree(GetProcessHeap(), 0, sc);
    return out;
}

static DWORD WINAPI MusLoadSongs(LPVOID unused) {
    (void)unused;
    char path[MAX_PATH], files[16][64]; short* pcm[16]; DWORD frames[16]; int nf = 0;
    wsprintfA(path, "%s\\brani.txt", g_musDir);
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        wsprintfA(path, "%s\\tracks.txt", g_musDir);
        f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    }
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
    /* better recordings in musica\sostituzioni (or music\replacements): any of the
       names, in either language, with or without the brano_ / track_ prefix */
    static const char* const kRepDir[2] = { "sostituzioni", "replacements" };
    static const char* const kRes[2] = { "risultato.txt", "result.txt" };
    for (int d = 0; d < 2; d++) for (int r = 0; r < 2; r++) {
        wsprintfA(path, "%s\\%s\\%s", g_musDir, kRepDir[d], kRes[r]); DeleteFileA(path);
    }
    wsprintfA(g_musRepDir, "%s\\%s", g_musDir, kRepDir[g_lang ? 1 : 0]);
    if (GetFileAttributesA(g_musRepDir) == INVALID_FILE_ATTRIBUTES)        /* the one that exists */
        wsprintfA(g_musRepDir, "%s\\%s", g_musDir, kRepDir[g_lang ? 0 : 1]);
    for (int fi = 0; fi < nf; fi++) {
        char nm[64];
        if (!pcm[fi]) continue;
        if (!_strnicmp(files[fi], "brano_", 6)) lstrcpynA(nm, files[fi] + 6, sizeof nm);
        else if (!_strnicmp(files[fi], "track_", 6)) lstrcpynA(nm, files[fi] + 6, sizeof nm);
        else continue;
        char* dot = strrchr(nm, '.'); if (dot) *dot = 0;
        int song = MusSongIndex(nm);
        if (song < 0) continue;
        int found = 0;
        for (int d = 0; d < 2 && !found; d++)
            for (int lang = 0; lang < 2 && !found; lang++)
                for (int pre = 0; pre < 3 && !found; pre++)
                    for (int ext = 0; ext < 2 && !found; ext++) {
                        wsprintfA(path, "%s\\%s\\%s%s.%s", g_musDir, kRepDir[d], pre == 0 ? "" : pre == 1 ? "brano_" : "track_",
                                  lang ? kSongEn[song] : kSongIt[song], ext ? "flac" : "wav");
                        found = GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
                        if (found) wsprintfA(g_musRepDir, "%s\\%s", g_musDir, kRepDir[d]);
                    }
        if (!found) continue;
        short* np = MusReplace(fi, pcm[fi], frames[fi], path, g_lang ? kSongEn[song] : kSongIt[song]);
        if (np) { HeapFree(GetProcessHeap(), 0, pcm[fi]); pcm[fi] = np; }
    }
    g_musSongsReady = 1;
    return 0;
}

/* the segment the player can go on with without waiting for the game: every
   soundtrack position consistent with the game's commands must agree on it */
static volatile DWORD g_musLastCmdTick;   /* when the game last asked for a music piece */
static int MusPredict(void) {
    if (!g_musSongsReady || !g_cands || g_musCur < 256) return -1;
    /* only while the game is still playing this music: if it has asked for nothing for
       longer than any piece lasts, it has moved on (end of the race, score screen...)
       and going on by ourselves would play the old music over the new one */
    if (GetTickCount() - g_musLastCmdTick > 10000) return -1;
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
    /* launcher volume x the game's own volume for the music channel (fades, see CmdDone) */
    int gain = g_musGain * g_musChanVol / 0x7C;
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
                        g_musStep[c] = g_musLast[c] - (g_mus[g_musCur].pcm[c] * gain >> 8);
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
        if (gain == 256) memcpy(dst + done * 2, m->pcm + g_musCurPos * 2, k * 4);
        else {
            const short* sp = m->pcm + g_musCurPos * 2; short* dp = dst + done * 2;
            for (DWORD i = 0; i < k * 2; i++) {
                int v = sp[i] * gain >> 8;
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
        /* the game's pause (P toggles 0x48F000, then the game waits in its window procedure):
           the music stops where it is at once and goes on from there, as with the save-state menu */
        {
            static int held;
            int gp = *(volatile int*)0x48F000 != 0;
            if (gp != held && g_musBuf) {
                EnterCriticalSection(&g_musLock);
                held = gp;
                if (gp) ((long (__stdcall*)(void*))(*(void***)g_musBuf)[18])(g_musBuf);
                else {
                    g_musGameAudioTick = GetTickCount();
                    ((long (__stdcall*)(void*, DWORD, DWORD, DWORD))(*(void***)g_musBuf)[12])(g_musBuf, 0, 0, 1 /* looping */);
                }
                LeaveCriticalSection(&g_musLock);
                MusLog(gp ? "game paused: music held" : "game resumed", 0, 0);
            }
            if (held) continue;
        }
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
    {   /* DirectSound mixes everything into the primary buffer's format, which the game
           sets to its sound CPU's 20833 Hz: our 48 kHz music lost everything above
           10 kHz (dull, "far away" sound). Raise it to 48 kHz stereo; the game's own
           20833 Hz audio is just converted up. */
        struct { DWORD size, flags, bytes, reserved; WAVEFORMATEX* fmt; } pd = { sizeof pd, 1 /* PRIMARYBUFFER */, 0, 0, NULL };
        void* prim = NULL;
        if (!((long (__stdcall*)(void*, void*, void**, void*))(*(void***)g_musDS)[3])(g_musDS, &pd, &prim, NULL) && prim) {
            WAVEFORMATEX pf = { 0 }; DWORD got = 0;
            ((long (__stdcall*)(void*, WAVEFORMATEX*, DWORD, DWORD*))(*(void***)prim)[5])(prim, &pf, sizeof pf, &got);
            MusLog("output format was %d Hz", (int)pf.nSamplesPerSec, 0);
            if (pf.nSamplesPerSec < MUS_RATE) {
                WAVEFORMATEX nf = { WAVE_FORMAT_PCM, 2, MUS_RATE, MUS_RATE * 4, 4, 16, 0 };
                long hr = ((long (__stdcall*)(void*, const WAVEFORMATEX*))(*(void***)prim)[14])(prim, &nf);
                ((long (__stdcall*)(void*, WAVEFORMATEX*, DWORD, DWORD*))(*(void***)prim)[5])(prim, &pf, sizeof pf, &got);
                MusLog("output format now %d Hz (SetFormat 0x%08X)", (int)pf.nSamplesPerSec, (int)hr);
            }
            ((unsigned long (__stdcall*)(void*))(*(void***)prim)[2])(prim);
        }
    }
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
    g_musLastCmdTick = GetTickCount();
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

/* save states: where the music is, kept with the board's state */
typedef struct {
    int cur, next, qn, q[MUS_QMAX], cands, candF[MUS_CANDS], candI[MUS_CANDS], ahead, waiting, chanVol;
    DWORD curPos, nextAt; LONGLONG curCmd, nextCmd, gamePos;
} MusState;
static void MusStateSave(MusState* m) {
    EnterCriticalSection(&g_musLock);
    m->cur = g_musCur; m->next = g_musNext; m->qn = g_musQn; memcpy(m->q, g_musQ, sizeof m->q);
    m->cands = g_cands; memcpy(m->candF, g_candF, sizeof m->candF); memcpy(m->candI, g_candI, sizeof m->candI);
    m->ahead = g_musAhead; m->waiting = g_musWaiting; m->chanVol = g_musChanVol;
    m->curPos = g_musCurPos; m->nextAt = g_musNextAt; m->curCmd = g_musCurCmd; m->nextCmd = g_musNextCmd;
    m->gamePos = g_musGamePos ? g_musGamePos() : 0;
    LeaveCriticalSection(&g_musLock);
}
static void MusStateLoad(const MusState* m) {
    /* (after a restart the player has not been started yet, and the whole soundtracks may
       still be loading: get both ready, as the game's first music command would) */
    if (g_musOn && (m->cur >= 0 || m->next >= 0)) {
        int segs = m->cur >= 256 || m->next >= 256;
        for (int i = 0; i < m->qn; i++) segs |= m->q[i] >= 256;
        DWORD t = GetTickCount();
        while (segs && !g_musSongsReady && GetTickCount() - t < 8000) Sleep(10);
        if (m->cur >= 0 && m->cur < 256) MusLoad(m->cur);
        if (m->next >= 0 && m->next < 256) MusLoad(m->next);
        for (int i = 0; i < m->qn; i++) if (m->q[i] >= 0 && m->q[i] < 256) MusLoad(m->q[i]);
        MusStart();
    }
    EnterCriticalSection(&g_musLock);
    LONGLONG d = (g_musGamePos ? g_musGamePos() : 0) - m->gamePos;     /* (the sound CPU's audio count is ours, it went on) */
    g_musCur = m->cur; g_musNext = m->next; g_musQn = m->qn; memcpy(g_musQ, m->q, sizeof m->q);
    g_cands = m->cands; memcpy(g_candF, m->candF, sizeof m->candF); memcpy(g_candI, m->candI, sizeof m->candI);
    g_musAhead = m->ahead; g_musWaiting = 0; g_musChanVol = m->chanVol;
    g_musCurPos = m->curPos; g_musNextAt = m->nextAt; g_musCurCmd = m->curCmd + d; g_musNextCmd = m->nextCmd + d;
    g_musLastCmdTick = GetTickCount();
    if (g_musCur >= 0) g_musCutReq = 1; else if (g_musNext < 0) g_musStopReq = 1;
    LeaveCriticalSection(&g_musLock);
}

static void MusStop(void) {
    EnterCriticalSection(&g_musLock);
    g_cands = 0; g_musAhead = 0; g_musQn = 0;
    if (g_musCur >= 0 || g_musNext >= 0) { g_musStopReq = 1; MusLog("stop", 0, 0); }
    LeaveCriticalSection(&g_musLock);
}

/* Every byte the 68020 sends to the sound CPU goes through here; fwd() passes it on.

   The game's sound code sometimes corrupts its own command stream: a command is
   cut by another one and loses bytes, e.g.
       26 5D 08 FC 86 69 [41 10 6A] 20 38 FF E8 80 7C 7F     (26... lost its last byte)
       26 70 08 FC 86 [41 10] 8D ...
   The emulated sound CPU then reads the following bytes out of step and plays
   garbage, sometimes a music piece on the music channel (heard as music on top of
   the music, and the game then waits seconds for that channel).
   The commands follow a strict grammar, so each one is collected whole, checked
   and only then passed on; a broken one is dropped and reading starts again at
   the next byte that can start a command:
       2c id a b 8x vol 7F     play sound id on channel c (x is c, but not always)
       4c hh ll                hh = 09..11
       6c 08|FF xx             xx >= F0
       8c vol 7F
       Cc                      stop channel c;   FF and anything else: one byte
   A music piece on channel 0 (2c with c = 0, a = FF) goes to the sound CPU at
   volume 0 (it keeps the timing: the game waits for channel 0 to finish before
   the next piece) and to our player. */
static unsigned char g_cmd[8];
static int g_cmdN, g_musFFRun;
static DWORD g_cmdDropped;
static int CmdLen(unsigned b) {
    switch (b & 0xF0) {
    case 0x20: return 7;
    case 0x40: case 0x60: case 0x80: return 3;
    default: return 1;
    }
}
static int CmdStart(unsigned b) { unsigned h = b & 0xF0; return h == 0x20 || h == 0x40 || h == 0x60 || h == 0x80 || h == 0xC0 || b == 0xFF; }
static int CmdOk(const unsigned char* m) {
    switch (m[0] & 0xF0) {
    case 0x20: return (m[4] & 0xF0) == 0x80 && m[6] == 0x7F;     /* the game itself sometimes gives another channel here */
    case 0x40: return m[1] >= 0x08 && m[1] <= 0x12;
    case 0x60: return (m[1] == 0x08 || m[1] == 0xFF) && m[2] >= 0xF0;
    case 0x80: return m[2] == 0x7F;
    default: return 1;
    }
}
static int MusHave(int id) {
    MusLoad(id);
    if (g_mus[id].pcm) return 1;
    for (int i = 256; g_musSongsReady && i < g_musSegs; i++) if (g_mus[i].id == id) return 1;
    return 0;
}
static void CmdDone(void (*fwd)(unsigned)) {          /* a whole, valid command */
    unsigned char* m = g_cmd;
    int n = CmdLen(m[0]);
    if (n == 1) {
        if (m[0] == 0xFF) { if (++g_musFFRun == 4) MusStop(); } else g_musFFRun = 0;
        if (m[0] == 0xC0) MusStop();
        fwd(m[0]);
        return;
    }
    g_musFFRun = 0;
    if (m[0] == 0x20 && m[2] == 0xFF && g_musOn && MusHave(m[1]) && MusStart()) {
        for (int i = 0; i < 7; i++) fwd(i == 5 ? 0 : m[i]);   /* volume 0 on the sound CPU */
        g_musChanVol = m[5];
        MusPlay(m[1]);
        return;
    }
    /* volume of the music channel ("80 vv 7F": fades at the end of a race, back to normal
       on the score table): ours follows it, the sound CPU's music stays silent */
    if (m[0] == 0x80 && g_musOn && g_musBuf) {
        g_musChanVol = m[1] > 0x7F ? 0x7F : m[1];
        fwd(m[0]); fwd(0); fwd(m[2]);
        return;
    }
    /* something else started on the music channel (a sound we do not play): it takes
       the channel, so our music stops as the sound CPU's would have */
    if (m[0] == 0x20 && g_musOn) { MusLog("channel 0 taken by sound %02X", m[1], 0); MusStop(); }
    for (int i = 0; i < n; i++) fwd(m[i]);
}
static void MusFeed(unsigned b, void (*fwd)(unsigned)) {
    unsigned char pend[16]; int np = 0;
    pend[np++] = (unsigned char)(b & 0xFF);
    for (int k = 0; k < np; k++) {
        unsigned c = pend[k];
        if (g_cmdN == 0 && !CmdStart(c) && g_cmdDropped) {
            g_cmdDropped++;                                  /* still out of step: skip until a command starts */
            continue;
        }
        g_cmd[g_cmdN++] = (unsigned char)c;
        if (g_cmdN < CmdLen(g_cmd[0])) continue;
        if (CmdOk(g_cmd)) {
            if (g_cmdDropped) { MusLog("sound stream: %d broken bytes dropped", (int)g_cmdDropped, 0); g_cmdDropped = 0; }
            CmdDone(fwd);
            g_cmdN = 0;
            continue;
        }
        int n = g_cmdN, j = 1;
        /* only its last bytes are missing, cut off by another command (e.g. the engine:
           "24 25 08 FC 84 68 | 41 10 4D"): complete it with the usual values, as the
           sound CPU would still have played it, and read the other command after it */
        int h = g_cmd[0] & 0xF0, cut = 0;
        if (h == 0x20 && (g_cmd[4] & 0xF0) == 0x80) {
            cut = CmdStart(g_cmd[6]) ? 6 : CmdStart(g_cmd[5]) ? 5 : 0;   /* usually only the 7F is lost */
        } else if (h == 0x80 && CmdStart(g_cmd[2])) cut = 2;
        if (cut) {
            unsigned char rest[8]; int nr = n - cut;
            memcpy(rest, g_cmd + cut, nr);
            if (cut == 5) g_cmd[5] = 0x70;                  /* volume lost too: a middle value */
            g_cmd[n - 1] = 0x7F;
            MusLog("sound stream: command %02X %02X completed", g_cmd[0], g_cmd[1]);
            CmdDone(fwd);
            g_cmdN = 0; g_cmdDropped = 0;
            memmove(pend + nr, pend + k + 1, np - k - 1);
            memcpy(pend, rest, nr);
            np = nr + np - k - 1; k = -1;
            continue;
        }
        /* broken: drop its first byte, read the rest again from the next command start */
        while (j < n && !CmdStart(g_cmd[j])) j++;
        g_cmdDropped += j;
        unsigned char rest[8]; int nr = n - j;
        memcpy(rest, g_cmd + j, nr);
        g_cmdN = 0;
        /* the remaining bytes go in front of whatever is still pending */
        memmove(pend + nr, pend + k + 1, np - k - 1);
        memcpy(pend, rest, nr);
        np = nr + np - k - 1; k = -1;
    }
}

static void MusInit(const char* ini) {
    char* p;
    InitializeCriticalSection(&g_musLock);
    if (!GetPrivateProfileIntA("Audio", "ExternalMusic", 1, ini)) return;
    int vol = GetPrivateProfileIntA("Audio", "MusicVolume", 100, ini);   /* percent */
    if (vol < 0) vol = 0;
    if (vol > 200) vol = 200;
    /* measured in races with the game's own music: inside its mix the music is about
       1.6x (+4 dB) louder than the extracted pieces, so 100 % here is 1.6x */
    g_musGain = vol * 410 / 100;
    {   /* the launcher's language (it sets g_lang again later): needed here for the names */
        char lang[16];
        GetPrivateProfileStringA("Launcher", "Language", "auto", lang, sizeof lang, ini);
        g_lang = !lstrcmpiA(lang, "it") ? 0 : !lstrcmpiA(lang, "en") ? 1 : PRIMARYLANGID(GetUserDefaultUILanguage()) != LANG_ITALIAN;
    }
    GetModuleFileNameA(NULL, g_musDir, MAX_PATH);
    p = strrchr(g_musDir, '\\'); strcpy(p ? p + 1 : g_musDir, "musica");
    if (GetFileAttributesA(g_musDir) == INVALID_FILE_ATTRIBUTES) strcpy(p ? p + 1 : g_musDir, "music");
    DWORD a = GetFileAttributesA(g_musDir);
    g_musOn = a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
    g_musGameAudioTick = GetTickCount();
    char lp[MAX_PATH];
    int wantLog = GetEnvironmentVariableA("RB_MUSLOG", lp, sizeof lp) != 0;
    if (!wantLog && GetPrivateProfileIntA("Debug", "AudioLog", 0, ini)) {   /* report for the user to send */
        lstrcpyA(lp, ini); char* q = strrchr(lp, '\\'); strcpy(q ? q + 1 : lp, "radikalb_music.log"); wantLog = 1;
    }
    if (wantLog) {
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
