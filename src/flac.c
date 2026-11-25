/*
 * Small FLAC decoder (included by music.c), enough for music files:
 * all channel layouts, 4..32 bit, CONSTANT / VERBATIM / FIXED / LPC subframes,
 * Rice residuals with escape codes, wasted bits. CRCs are not checked; the
 * decoder was verified against the MD5 of the audio stored in the file.
 *
 * FlacDecode(data, size, cb, user): calls cb once per frame with one int
 * array per channel (block samples each) and returns 0 on success.
 */

typedef struct {
    const unsigned char* p; DWORD size, pos;   /* pos in bits */
} FlacBits;

static unsigned FlacGet(FlacBits* b, int n) {      /* n <= 32 */
    unsigned long long v = 0;
    for (int i = 0; i < n; i++) {
        DWORD byte = b->pos >> 3;
        unsigned bit = byte < b->size ? (b->p[byte] >> (7 - (b->pos & 7))) & 1 : 0;
        v = (v << 1) | bit; b->pos++;
    }
    return (unsigned)v;
}
static int FlacGetS(FlacBits* b, int n) {          /* signed, n <= 32 */
    if (!n) return 0;
    unsigned v = FlacGet(b, n);
    if (n < 32 && (v >> (n - 1)) & 1) v |= ~0u << n;
    return (int)v;
}
static unsigned FlacUnary(FlacBits* b) {
    unsigned q = 0;
    while (b->pos < b->size * 8) {
        DWORD byte = b->pos >> 3;
        if (!(b->pos & 7) && !b->p[byte]) { q += 8; b->pos += 8; continue; }   /* a whole zero byte */
        if ((b->p[byte] >> (7 - (b->pos & 7))) & 1) { b->pos++; return q; }
        q++; b->pos++;
    }
    return q;
}

static int FlacResidual(FlacBits* b, int* s, int block, int order) {
    int method = FlacGet(b, 2);
    if (method > 1) return -1;
    int pbits = method ? 5 : 4, esc = method ? 31 : 15;
    int po = FlacGet(b, 4), parts = 1 << po, i = order;
    for (int p = 0; p < parts; p++) {
        int n = (block >> po) - (p ? 0 : order);
        if (n < 0) return -1;
        int k = FlacGet(b, pbits);
        if (k == esc) {
            int nb = FlacGet(b, 5);
            for (int j = 0; j < n; j++) s[i++] = FlacGetS(b, nb);
        } else {
            for (int j = 0; j < n; j++) {
                unsigned v = (FlacUnary(b) << k) | (k ? FlacGet(b, k) : 0);
                s[i++] = (int)(v >> 1) ^ -(int)(v & 1);
            }
        }
    }
    return 0;
}

static int FlacSubframe(FlacBits* b, int* s, int block, int bps) {
    if (FlacGet(b, 1)) return -1;
    int type = FlacGet(b, 6), wasted = 0;
    if (FlacGet(b, 1)) { wasted = 1; while (!FlacGet(b, 1)) wasted++; }
    bps -= wasted;
    if (type == 0) {                                   /* CONSTANT */
        int v = FlacGetS(b, bps);
        for (int i = 0; i < block; i++) s[i] = v;
    } else if (type == 1) {                            /* VERBATIM */
        for (int i = 0; i < block; i++) s[i] = FlacGetS(b, bps);
    } else if (type >= 8 && type <= 12) {              /* FIXED, order 0..4 */
        int order = type - 8;
        for (int i = 0; i < order; i++) s[i] = FlacGetS(b, bps);
        if (FlacResidual(b, s, block, order)) return -1;
        for (int i = order; i < block; i++) {
            long long r = s[i];
            switch (order) {
            case 1: r += s[i - 1]; break;
            case 2: r += 2LL * s[i - 1] - s[i - 2]; break;
            case 3: r += 3LL * s[i - 1] - 3LL * s[i - 2] + s[i - 3]; break;
            case 4: r += 4LL * s[i - 1] - 6LL * s[i - 2] + 4LL * s[i - 3] - s[i - 4]; break;
            }
            s[i] = (int)r;
        }
    } else if (type >= 32) {                           /* LPC, order 1..32 */
        int order = type - 31, coef[32];
        for (int i = 0; i < order; i++) s[i] = FlacGetS(b, bps);
        int prec = FlacGet(b, 4) + 1;
        if (prec == 16) return -1;
        int shift = FlacGetS(b, 5);
        if (shift < 0) shift = 0;
        for (int i = 0; i < order; i++) coef[i] = FlacGetS(b, prec);
        if (FlacResidual(b, s, block, order)) return -1;
        for (int i = order; i < block; i++) {
            long long sum = 0;
            for (int j = 0; j < order; j++) sum += (long long)coef[j] * s[i - 1 - j];
            s[i] += (int)(sum >> shift);
        }
    } else return -1;
    if (wasted) for (int i = 0; i < block; i++) s[i] = (int)((unsigned)s[i] << wasted);
    return 0;
}

typedef void (*FlacFrameCb)(void* user, int* const* ch, int nch, int block, int bps);

/* info: rate, channels, bits per sample, total samples, md5 (from STREAMINFO) */
typedef struct { DWORD rate; int ch, bps; unsigned long long total; unsigned char md5[16]; } FlacInfo;

static int FlacDecode(const unsigned char* d, DWORD size, FlacInfo* info, FlacFrameCb cb, void* user) {
    if (size < 42 || memcmp(d, "fLaC", 4)) return -1;
    DWORD o = 4; int last = 0, haveInfo = 0;
    while (!last && o + 4 <= size) {                   /* metadata blocks */
        last = d[o] >> 7; int type = d[o] & 127;
        DWORD len = ((DWORD)d[o + 1] << 16) | ((DWORD)d[o + 2] << 8) | d[o + 3];
        if (type == 0 && len >= 34 && o + 4 + 34 <= size) {
            FlacBits b = { d + o + 4, 34, 0 };
            FlacGet(&b, 16); FlacGet(&b, 16); FlacGet(&b, 24); FlacGet(&b, 24);
            info->rate = FlacGet(&b, 20); info->ch = FlacGet(&b, 3) + 1; info->bps = FlacGet(&b, 5) + 1;
            info->total = ((unsigned long long)FlacGet(&b, 4) << 32) | FlacGet(&b, 32);
            memcpy(info->md5, d + o + 4 + 18, 16);
            haveInfo = 1;
        }
        o += 4 + len;
    }
    if (!haveInfo || o >= size) return -1;
    int* buf[8] = { 0 }; int cap = 0, rc = 0;
    FlacBits b = { d, size, o * 8 };
    while (b.pos / 8 + 2 < size) {
        if (FlacGet(&b, 14) != 0x3FFE) { rc = -2; break; }   /* lost sync */
        FlacGet(&b, 1); FlacGet(&b, 1);
        int bsCode = FlacGet(&b, 4), srCode = FlacGet(&b, 4), chCode = FlacGet(&b, 4), ssCode = FlacGet(&b, 3);
        FlacGet(&b, 1);
        unsigned c = FlacGet(&b, 8);                        /* UTF-8 style frame / sample number */
        int more = 0;
        while (c & (0x80 >> more) && more < 7) more++;
        for (int i = 1; i < more; i++) FlacGet(&b, 8);
        int block = bsCode == 1 ? 192 : bsCode <= 5 ? 576 << (bsCode - 2) : bsCode == 6 ? (int)FlacGet(&b, 8) + 1
                  : bsCode == 7 ? (int)FlacGet(&b, 16) + 1 : 256 << (bsCode - 8);
        if (srCode == 12) FlacGet(&b, 8); else if (srCode == 13 || srCode == 14) FlacGet(&b, 16);
        FlacGet(&b, 8);                                      /* CRC-8 */
        static const int kBps[8] = { 0, 8, 12, 0, 16, 20, 24, 32 };
        int bps = ssCode ? kBps[ssCode] : info->bps;
        int nch = chCode < 8 ? chCode + 1 : 2;
        if (bsCode == 0 || !bps || nch > 8 || chCode > 10) { rc = -3; break; }
        if (block > cap) {
            for (int i = 0; i < 8; i++) {
                int* nb = (int*)HeapReAlloc(GetProcessHeap(), 0, buf[i] ? buf[i] : HeapAlloc(GetProcessHeap(), 0, 4), block * sizeof(int));
                if (!nb) { rc = -4; break; }
                buf[i] = nb;
            }
            if (rc) break;
            cap = block;
        }
        for (int c2 = 0; c2 < nch && !rc; c2++) {
            int side = (chCode == 8 && c2 == 1) || (chCode == 9 && c2 == 0) || (chCode == 10 && c2 == 1);
            if (FlacSubframe(&b, buf[c2], block, bps + side)) rc = -5;
        }
        if (rc) break;
        int *l = buf[0], *r = buf[1];
        if (chCode == 8) for (int i = 0; i < block; i++) r[i] = l[i] - r[i];
        else if (chCode == 9) for (int i = 0; i < block; i++) l[i] += r[i];
        else if (chCode == 10) for (int i = 0; i < block; i++) {
            int mid = (int)(((unsigned)l[i] << 1) | (r[i] & 1)), sd = r[i];
            l[i] = (mid + sd) >> 1; r[i] = (mid - sd) >> 1;
        }
        cb(user, buf, nch, block, bps);
        b.pos = (b.pos + 7) & ~7u;                           /* byte align */
        b.pos += 16;                                         /* CRC-16 */
    }
    for (int i = 0; i < 8; i++) if (buf[i]) HeapFree(GetProcessHeap(), 0, buf[i]);
    return rc;
}
