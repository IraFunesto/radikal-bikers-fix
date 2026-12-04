/*
 * More pictures than the game's 60 a second (included by native.c). [Video] FrameRate.
 *
 * The game goes on making 60 frames a second, its own speed. The last two are kept, and the
 * pictures in between are drawn from them, so what is shown is up to one frame behind.
 * The polygon list has no names for things, so the polygons of the two frames are paired by
 * texture, palette and place. A polygon's planes give, for each texel, where it is in the
 * camera's space: M = z0 inverse(planes), a point is M (u, v, 1). That is linear, so the mean of
 * the two frames' M is the polygon half way: no vertex has to be followed.
 * What was not there the frame before (it has just come in sight) is moved back by how the
 * camera moved, worked out from all the others.
 */
#define TW_MAXP 5000            /* (the list holds 81920 words, 19 a polygon at least) */
#define TW_MAXV 24576
typedef struct { double R[9], d[3], sc, ang, ax[3], pa[3], pb[3], rad; int D; } TwSpin;
typedef struct {
    unsigned id[TW_MAXP]; unsigned short ob[TW_MAXP];      /* which face of the model ROM (0: none), of which object */
    TwObj obj[TWO_MAX]; int no; short om[TWO_MAX], rep[TWO_MAX]; unsigned char gonea[TWO_MAX]; unsigned char spin[TWO_MAX]; TwSpin sp[TWO_MAX];   /* spin: 1 turned in between, 2 movement known */
    unsigned short turn[TW_MAXP];                          /* its object, if turned */
    double f;
    NatPoly q[TW_MAXP]; unsigned char mode[TW_MAXP]; unsigned first[TW_MAXP + 1];
    float vx[TW_MAXV], vy[TW_MAXV];
    double M[TW_MAXP][9]; unsigned char ok[TW_MAXP];       /* where its texels are (camera space) */
    double MA[TW_MAXP][9]; unsigned char tw[TW_MAXP];      /* the same a frame before; 0: it stays as it is */
    unsigned char cl[TW_MAXP];                             /* its corners are not those of the frame before: cut by the game */
    float ax[TW_MAXV], ay[TW_MAXV], az[TW_MAXV], bx[TW_MAXV], by[TW_MAXV], bz[TW_MAXV];   /* corners a frame before (in space), depths */
    int match[TW_MAXP]; int next[TW_MAXP];
    int n, ng; unsigned seq;                               /* ng: after them, the ones of the frame before that are gone now */
    int cut, nsolid, nmatched; double G[12];
    unsigned short pals[128 * 256];
    LONGLONG due, period;
    float w, h, offx, offy, s, xmax, ymax;
} TwSlot;

static int TwInv(const double* m, double* o) {
    double c0 = m[4] * m[8] - m[5] * m[7], c1 = m[5] * m[6] - m[3] * m[8], c2 = m[3] * m[7] - m[4] * m[6];
    double d = m[0] * c0 + m[1] * c1 + m[2] * c2;
    double big = 0; for (int i = 0; i < 9; i++) if (fabs(m[i]) > big) big = fabs(m[i]);
    if (!(fabs(d) > 1e-14 * big * big * big) || d != d) return 0;
    d = 1 / d;
    o[0] = c0 * d; o[1] = (m[2] * m[7] - m[1] * m[8]) * d; o[2] = (m[1] * m[5] - m[2] * m[4]) * d;
    o[3] = c1 * d; o[4] = (m[0] * m[8] - m[2] * m[6]) * d; o[5] = (m[2] * m[3] - m[0] * m[5]) * d;
    o[6] = c2 * d; o[7] = (m[1] * m[6] - m[0] * m[7]) * d; o[8] = (m[0] * m[4] - m[1] * m[3]) * d;
    return 1;
}
/* planes as rows u/z, v/z, 1/z over (x, y, 1) */
static void TwRows(const NatPoly* q, double* r) {
    r[0] = q->b[1]; r[1] = q->b[0]; r[2] = q->c[0];
    r[3] = q->a[1]; r[4] = q->a[0]; r[5] = q->b[2];
    r[6] = q->a[3]; r[7] = q->a[2]; r[8] = q->b[3];
}
static float TwFocal(void);
static void TwPrep(TwSlot* s) {
    s->f = TwFocal(); memset(s->turn, 0, sizeof s->turn);
    for (int i = 0; i < s->n; i++) {
        double r[9]; TwRows(&s->q[i], r);
        s->ok[i] = (unsigned char)TwInv(r, s->M[i]);
        double z0 = s->q[i].c[1]; if (z0 == 0) s->ok[i] = 0;
        for (int k = 0; k < 9; k++) s->M[i][k] *= z0;
    }
}
static void TwMul(const double* M, double u, double v, double* p) { for (int k = 0; k < 3; k++) p[k] = M[k * 3] * u + M[k * 3 + 1] * v + M[k * 3 + 2]; }
static void TwUv(const NatPoly* q, double x, double y, double* u, double* v, double* z) {
    double o = q->a[2] * y + q->a[3] * x + q->b[3]; *z = q->c[1] / o;
    *u = (q->b[0] * y + q->b[1] * x + q->c[0]) / o; *v = (q->a[0] * y + q->a[1] * x + q->b[2]) / o;
}
static unsigned TwKey(const TwSlot* s, int i) { return (s->q[i].d[0] * 31u + s->q[i].d[1] * 7u + s->mode[i] + (s->q[i].c[1] < 0 ? 4u : 0)) * 2654435761u >> 20; }

/* ---- things with a name: the DSP tells which face of the model ROM each solid polygon is, and of
   which object of the frame (dsound_proxy.c, FaceSeen). Objects are paired whole, by having a face in
   common and by place, then their faces by name: the same texture all round a wheel cannot confuse them. */
static float TwFocal(void) { float f = *(volatile float*)(0x4ab000u + 0x809C70u * 4u); return f > 50 && f < 5000 ? f : 500; }
typedef struct { float c; short oa, ob; } TwCand;
static int TwCandCmp(const void* x, const void* y) { float a = ((const TwCand*)x)->c, b = ((const TwCand*)y)->c; return a < b ? -1 : a > b; }
static void TwObjects(const TwSlot* a, TwSlot* b, const double* G) {
    static int head[8192], nx[TW_MAXP]; static TwCand cd[16384]; static unsigned char ta[TWO_MAX]; static unsigned char tried[TWO_MAX];
    int nc = 0;
    memset(head, -1, sizeof head);
    for (int i = a->n - 1; i >= 0; i--) if (a->id[i] && a->ok[i]) { unsigned k = a->id[i] * 2654435761u >> 19; nx[i] = head[k]; head[k] = i; }
    for (int o = 0; o < b->no; o++) b->om[o] = -1;
    memset(ta, 0, sizeof ta); memset(tried, 0, sizeof tried);
    for (int j = 0; j < b->n; j++) {
        if (!b->id[j] || !b->ok[j]) continue;
        int o = b->ob[j]; if (tried[o] >= 4) continue;
        int hit = 0;
        for (int i = head[b->id[j] * 2654435761u >> 19]; i >= 0; i = nx[i]) {
            if (a->id[i] != b->id[j]) continue;
            hit = 1; if (nc >= 16384) break;
            const TwObj *A = &a->obj[a->ob[i]], *O = &b->obj[o]; double f = b->f;
            double p[3] = { O->t[0] * f, O->t[1] * f, O->t[2] }, g[3], e = 0, e1 = 0;
            for (int r = 0; r < 3; r++) g[r] = G[r * 4] * p[0] + G[r * 4 + 1] * p[1] + G[r * 4 + 2] * p[2] + G[r * 4 + 3];
            double q[3] = { A->t[0] * f, A->t[1] * f, A->t[2] };
            for (int r = 0; r < 3; r++) { double w = r < 2 ? 1 / f : 1; e += (q[r] - g[r]) * (q[r] - g[r]) * w * w; e1 += (q[r] - p[r]) * (q[r] - p[r]) * w * w; }
            double d = sqrt((double)O->t[0] * O->t[0] + (double)O->t[1] * O->t[1] + (double)O->t[2] * O->t[2]), rr = fabs(O->r);
            if (d < rr) d = rr; if (d < 1) d = 1;
            double n = f / d, lim = 25 + rr * n * 0.5; if (lim > 120) lim = 120;
            e = sqrt(e) * n; e1 = sqrt(e1) * n + 1; if (e1 < e) e = e1;
            if (e > lim) continue;
            cd[nc].c = (float)e + 0.02f * (float)abs((int)a->ob[i] - o); cd[nc].oa = (short)a->ob[i]; cd[nc].ob = (short)o; nc++;
        }
        if (hit) tried[o]++;
    }
    qsort(cd, nc, sizeof cd[0], TwCandCmp);
    for (int c = 0; c < nc; c++) if (b->om[cd[c].ob] < 0 && !ta[cd[c].oa]) { b->om[cd[c].ob] = cd[c].oa; ta[cd[c].oa] = 1; }
    /* what is animated by changing model every frame (explosions): the new one takes the place of the old one */
    static unsigned char ha[TWO_MAX], hb[TWO_MAX]; memset(ha, 0, sizeof ha); memset(hb, 0, sizeof hb); memset(b->gonea, 0, sizeof b->gonea);
    for (int i = 0; i < a->n; i++) if (a->id[i]) ha[a->ob[i]] = 1;
    for (int j = 0; j < b->n; j++) if (b->id[j]) hb[b->ob[j]] = 1;
    for (int o = 0; o < b->no; o++) {
        b->rep[o] = -1; if (b->om[o] >= 0 || !hb[o]) continue;
        const TwObj* O = &b->obj[o]; double f = b->f, p[3] = { O->t[0] * f, O->t[1] * f, O->t[2] }, g[3], best = 12;
        for (int r = 0; r < 3; r++) g[r] = G[r * 4] * p[0] + G[r * 4 + 1] * p[1] + G[r * 4 + 2] * p[2] + G[r * 4 + 3];
        double d = sqrt((double)O->t[0] * O->t[0] + (double)O->t[1] * O->t[1] + (double)O->t[2] * O->t[2]), rr = fabs(O->r);
        if (rr < 1000 && d < rr) d = rr;      /* (32767 means: always drawn) */
        if (d < 1) d = 1;
        for (int x = 1; x < a->no; x++) {
            if (!ha[x] || ta[x]) continue;
            const TwObj* A = &a->obj[x]; double dx = A->t[0] - g[0] / f, dy = A->t[1] - g[1] / f, dz = A->t[2] - g[2], e = sqrt(dx * dx + dy * dy + dz * dz) * f / d;
            double ex = A->t[0] - O->t[0], ey = A->t[1] - O->t[1], ez = A->t[2] - O->t[2], e1 = sqrt(ex * ex + ey * ey + ez * ez) * f / d + 1;
            if (e1 < e) e = e1;
            if (e < best) { best = e; b->rep[o] = (short)x; }
        }
        if (b->rep[o] >= 0) { b->gonea[b->rep[o]] = 1; ta[b->rep[o]] = 1; }
    }
    for (int j = 0; j < b->n; j++) {
        b->match[j] = -1; if (!b->id[j] || !b->ok[j]) continue;
        b->nsolid++;
        int oa = b->om[b->ob[j]]; if (oa < 0) continue;
        for (int i = head[b->id[j] * 2654435761u >> 19]; i >= 0; i = nx[i]) if (a->id[i] == b->id[j] && a->ob[i] == oa) { b->match[j] = i; b->nmatched++; break; }
    }
}
/* the turn, growth and shift that takes points p to q (n of them, weights w): Horn's quaternions */
typedef struct { double pp[3], qq[3], S[3][3], w, p2, q2; } TwFit;
static void TwFitAdd(TwFit* F, const double* p, const double* q, double w) {
    F->w += w;
    for (int r = 0; r < 3; r++) { F->pp[r] += w * p[r]; F->qq[r] += w * q[r]; F->p2 += w * p[r] * p[r]; F->q2 += w * q[r] * q[r]; for (int c = 0; c < 3; c++) F->S[r][c] += w * p[r] * q[c]; }
}
static int TwFitDo(const TwFit* F, double* R, double* sc, double* d, double* rms) {
    if (F->w <= 0) return 0;
    double P[3], Q[3], S[3][3], p2 = F->p2, q2 = F->q2;
    for (int r = 0; r < 3; r++) { P[r] = F->pp[r] / F->w; Q[r] = F->qq[r] / F->w; }
    for (int r = 0; r < 3; r++) { p2 -= F->w * P[r] * P[r]; q2 -= F->w * Q[r] * Q[r]; for (int c = 0; c < 3; c++) S[r][c] = F->S[r][c] - F->w * P[r] * Q[c]; }
    if (!(p2 > 1e-9) || !(q2 > 1e-9)) return 0;
    double N[4][4] = {
        { S[0][0] + S[1][1] + S[2][2], S[1][2] - S[2][1], S[2][0] - S[0][2], S[0][1] - S[1][0] },
        { 0, S[0][0] - S[1][1] - S[2][2], S[0][1] + S[1][0], S[2][0] + S[0][2] },
        { 0, 0, -S[0][0] + S[1][1] - S[2][2], S[1][2] + S[2][1] },
        { 0, 0, 0, -S[0][0] - S[1][1] + S[2][2] } }, V[4][4] = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 }, { 0, 0, 0, 1 } };
    for (int r = 0; r < 4; r++) for (int c = 0; c < r; c++) N[r][c] = N[c][r];
    for (int sw = 0; sw < 24; sw++) {          /* Jacobi */
        double off = 0; for (int r = 0; r < 4; r++) for (int c = r + 1; c < 4; c++) off += N[r][c] * N[r][c];
        if (off < 1e-18 * (p2 * q2 + 1e-30)) break;
        for (int x = 0; x < 4; x++) for (int y = x + 1; y < 4; y++) {
            if (N[x][y] == 0) continue;
            double th = (N[y][y] - N[x][x]) / (2 * N[x][y]), t = (th >= 0 ? 1 : -1) / (fabs(th) + sqrt(th * th + 1)), c = 1 / sqrt(t * t + 1), s = t * c;
            for (int k = 0; k < 4; k++) { double u = N[k][x], v = N[k][y]; N[k][x] = c * u - s * v; N[k][y] = s * u + c * v; }
            for (int k = 0; k < 4; k++) { double u = N[x][k], v = N[y][k]; N[x][k] = c * u - s * v; N[y][k] = s * u + c * v; }
            for (int k = 0; k < 4; k++) { double u = V[k][x], v = V[k][y]; V[k][x] = c * u - s * v; V[k][y] = s * u + c * v; }
        }
    }
    int m = 0; for (int k = 1; k < 4; k++) if (N[k][k] > N[m][m]) m = k;
    double w = V[0][m], x = V[1][m], y = V[2][m], z = V[3][m];
    R[0] = w * w + x * x - y * y - z * z; R[1] = 2 * (x * y - w * z); R[2] = 2 * (x * z + w * y);
    R[3] = 2 * (x * y + w * z); R[4] = w * w - x * x + y * y - z * z; R[5] = 2 * (y * z - w * x);
    R[6] = 2 * (x * z - w * y); R[7] = 2 * (y * z + w * x); R[8] = w * w - x * x - y * y + z * z;
    *sc = sqrt(q2 / p2);
    double e = q2 + *sc * *sc * p2 - 2 * *sc * N[m][m]; *rms = sqrt(e > 0 ? e / F->w : 0);
    for (int r = 0; r < 3; r++) d[r] = Q[r] - *sc * (R[r * 3] * P[0] + R[r * 3 + 1] * P[1] + R[r * 3 + 2] * P[2]);
    return 1;
}
/* how each paired object moved; those that turned a lot (wheels, what is knocked flying) are turned, not slid, in between */
static void TwSpins(const TwSlot* a, TwSlot* b, const double* G) {
    static TwFit fit[TWO_MAX]; static double dev[TWO_MAX]; double f = b->f;
    memset(dev, 0, sizeof(double) * (unsigned)b->no);      /* (how far from where the camera alone would have put it, on the screen) */
    memset(fit, 0, sizeof(TwFit) * (unsigned)b->no);
    for (int o = 0; o < b->no; o++) b->spin[o] = 0;
    for (int j = 0; j < b->n; j++) {
        int i = b->match[j]; if (i < 0 || !b->id[j]) continue;
        int k0 = b->first[j], k = b->first[j + 1] - k0;
        for (int c = 0; c < k; c++) {
            double u, v, z, p[3], q[3]; TwUv(&b->q[j], b->vx[k0 + c], b->vy[k0 + c], &u, &v, &z);
            if (!(z > 0)) continue;
            TwMul(a->M[i], u, v, p); TwMul(b->M[j], u, v, q);
            { double g[3]; for (int r = 0; r < 3; r++) g[r] = G[r * 4] * q[0] + G[r * 4 + 1] * q[1] + G[r * 4 + 2] * q[2] + G[r * 4 + 3];
              if (p[2] > 0 && g[2] > 0) { double dx = p[0] / p[2] - g[0] / g[2], dy = p[1] / p[2] - g[1] / g[2]; dev[b->ob[j]] += sqrt(dx * dx + dy * dy); } else dev[b->ob[j]] += 100; }
            for (int r = 0; r < 2; r++) { p[r] /= f; q[r] /= f; }
            TwFitAdd(&fit[b->ob[j]], p, q, 1);
        }
    }
    /* the camera's own turn (b -> a) */
    double gt = 0, gm[9], gl = 0; for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) { double wr = r < 2 ? 1 / f : 1, wc = c < 2 ? f : 1; gm[r * 3 + c] = G[r * 4 + c] * wr * wc; gl += gm[r * 3 + c] * gm[r * 3 + c]; }
    gl = sqrt(gl / 3); (void)gt;
    for (int o = 0; o < b->no; o++) {
        double R[9], sc, d[3], rms; if (b->om[o] < 0 || fit[o].w < 6 || !TwFitDo(&fit[o], R, &sc, d, &rms)) continue;
        double rad = fabs(b->obj[o].r), tr = 0; if (rad < 1) rad = 1;
        for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) tr += R[r * 3 + c] * gm[c * 3 + r] / gl;      /* R then back with the camera: the turn it made itself */
        double rel = acos((tr - 1) / 2 > 1 ? 1 : (tr - 1) / 2 < -1 ? -1 : (tr - 1) / 2);
        TwSpin* S = &b->sp[o];
        if (rms > 0.12 * rad + 0.2 || sc < 0.4 || sc > 2.5) continue;
        S->D = 1; S->sc = sc; memcpy(S->R, R, sizeof S->R); memcpy(S->d, d, sizeof S->d);
        if (rel < 0.14) { b->spin[o] = 2; continue; }
        if (dev[o] < 1.5 * fit[o].w) continue;           /* (far away: the turn is only the corners' rounding) */
        double t2 = (R[0] + R[4] + R[8] - 1) / 2; S->ang = acos(t2 > 1 ? 1 : t2 < -1 ? -1 : t2);
        double ax[3] = { R[7] - R[5], R[2] - R[6], R[3] - R[1] }, l = sqrt(ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2]);
        if (l < 1e-6) {       /* half a turn: the axis is in R + 1 */
            int m = R[0] > R[4] ? (R[0] > R[8] ? 0 : 2) : R[4] > R[8] ? 1 : 2; for (int r = 0; r < 3; r++) ax[r] = R[r * 3 + m] + (r == m); l = sqrt(ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2]); if (l < 1e-6) continue;
        }
        for (int r = 0; r < 3; r++) S->ax[r] = ax[r] / l;
        const TwObj *A = &a->obj[b->om[o]], *O = &b->obj[o]; double er = 0;
        for (int r = 0; r < 3; r++) { double x = sc * (R[r * 3] * A->t[0] + R[r * 3 + 1] * A->t[1] + R[r * 3 + 2] * A->t[2]) + d[r]; S->pa[r] = A->t[r]; S->pb[r] = O->t[r]; er += (x - O->t[r]) * (x - O->t[r]); }
        /* round its own origin if that is inside it (a wheel's axle); the rider's parts have theirs elsewhere: round their middle */
        double qm[3], sp2 = fit[o].q2 / fit[o].w, off = 0;
        for (int r = 0; r < 3; r++) { qm[r] = fit[o].qq[r] / fit[o].w; sp2 -= qm[r] * qm[r]; off += (qm[r] - O->t[r]) * (qm[r] - O->t[r]); }
        if (sqrt(er) > 0.25 * rad + 1 || off > sp2) for (int r = 0; r < 3; r++) S->pa[r] = fit[o].pp[r] / fit[o].w, S->pb[r] = fit[o].qq[r] / fit[o].w;
        S->rad = 2 * sqrt(sp2 > 0 ? sp2 : 0) + 1;
        b->spin[o] = 1;
    }
}
/* where an object's texels are at t, from where they are in b */
static void TwSpinAt(const TwSpin* S, double f, const double* M, double t, double* o) {
    double an = S->ang * (t - 1), c = cos(an), s = sin(an), k = pow(S->sc, t - 1), x = S->ax[0], y = S->ax[1], z = S->ax[2];
    double R[9] = { c + x * x * (1 - c), x * y * (1 - c) - z * s, x * z * (1 - c) + y * s, y * x * (1 - c) + z * s, c + y * y * (1 - c), y * z * (1 - c) - x * s, z * x * (1 - c) - y * s, z * y * (1 - c) + x * s, c + z * z * (1 - c) };
    for (int e = 0; e < 3; e++) {
        double v[3] = { M[e] / f, M[3 + e] / f, M[6 + e] };
        if (e == 2) for (int r = 0; r < 3; r++) v[r] -= S->pb[r];
        for (int r = 0; r < 3; r++) { double w = k * (R[r * 3] * v[0] + R[r * 3 + 1] * v[1] + R[r * 3 + 2] * v[2]); if (e == 2) w += S->pa[r] + (S->pb[r] - S->pa[r]) * t; o[r * 3 + e] = r < 2 ? w * f : w; }
    }
}
/* the same texels a frame before (dir 0) or after (1) by the object's movement */
static void TwSpinMap(const TwSpin* S, double f, const double* M, int dir, double* o) {
    for (int e = 0; e < 3; e++) {
        double v[3] = { M[e] / f, M[3 + e] / f, M[6 + e] }, w[3];
        if (dir) for (int r = 0; r < 3; r++) w[r] = S->sc * (S->R[r * 3] * v[0] + S->R[r * 3 + 1] * v[1] + S->R[r * 3 + 2] * v[2]) + (e == 2 ? S->d[r] : 0);
        else { if (e == 2) for (int r = 0; r < 3; r++) v[r] -= S->d[r]; for (int r = 0; r < 3; r++) w[r] = (S->R[r] * v[0] + S->R[3 + r] * v[1] + S->R[6 + r] * v[2]) / S->sc; }
        for (int r = 0; r < 3; r++) o[r * 3 + e] = r < 2 ? w[r] * f : w[r];
    }
}
/* a face seen exactly edge-on has planes too rough to turn it: its corners would fly off. Half way they must still be near the middle */
static int TwSpinOk(const TwSpin* S, double f, const double* M, const NatPoly* q, const float* x, const float* y, int k) {
    for (int e = 0; e <= 2; e++) {
        double m[9], t = e * 0.5; TwSpinAt(S, f, M, t, m);
        for (int c = 0; c < k; c++) {
            double u, v, z, p[3], d = 0; TwUv(q, x[c], y[c], &u, &v, &z); TwMul(m, u, v, p); p[0] /= f; p[1] /= f;
            for (int r = 0; r < 3; r++) { double w = p[r] - (S->pa[r] + (S->pb[r] - S->pa[r]) * t); d += w * w; }
            if (!(d < S->rad * S->rad * (S->sc > 1 ? S->sc * S->sc : 1 / (S->sc * S->sc)))) return 0;
        }
    }
    return 1;
}
static double TwDet(const double* m) { return m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]); }

/* pair the polygons of b with those of a, going by G (camera of b -> camera of a) */
static void TwMatch(const TwSlot* a, TwSlot* b, const double* G) {
    static int head[4096]; static int nx[TW_MAXP]; static int taken[TW_MAXP]; static float cost[TW_MAXP];
    memset(head, -1, sizeof head);
    for (int i = a->n - 1; i >= 0; i--) { taken[i] = -1; if (!a->ok[i] || a->id[i]) continue; unsigned k = TwKey(a, i); nx[i] = head[k]; head[k] = i; }
    b->nsolid = b->nmatched = 0; TwObjects(a, b, G); int off = 0; double lr[3] = { 0, 0, 0 };
    for (int j = 0; j < b->n; j++) {
        if (b->id[j]) continue;
        b->match[j] = -1; if (!b->ok[j]) continue;
        int flat = b->q[j].c[1] < 0, k0 = b->first[j], k = b->first[j + 1] - k0; if (k > 4) k = 4;
        double u[4], v[4], px[4], py[4], pz[4], gx[4], gy[4], own[4][3];
        for (int c = 0; c < k; c++) {
            double z, p[3], g[3]; TwUv(&b->q[j], b->vx[k0 + c], b->vy[k0 + c], &u[c], &v[c], &z); TwMul(b->M[j], u[c], v[c], p);
            if (flat) memcpy(g, p, sizeof g); else for (int e = 0; e < 3; e++) g[e] = G[e * 4] * p[0] + G[e * 4 + 1] * p[1] + G[e * 4 + 2] * p[2] + G[e * 4 + 3];
            memcpy(own[c], p, sizeof p); gx[c] = g[0]; gy[c] = g[1]; pz[c] = g[2]; px[c] = g[0] / g[2]; py[c] = g[1] / g[2];
        }
        float best = 1e9f; int bi = -1;
        for (int i = head[TwKey(b, j)]; i >= 0; i = nx[i]) {
            if (a->q[i].d[0] != b->q[j].d[0] || a->q[i].d[1] != b->q[j].d[1] || a->mode[i] != b->mode[j]) continue;
            double e = 0, e1 = 0, e2 = 0; int good = 1;
            for (int c = 0; c < k && good; c++) {
                double p[3]; TwMul(a->M[i], u[c], v[c], p);
                if (p[2] != p[2]) { good = 0; break; }
                if (flat) {
                    if (p[2] * pz[c] <= 0) { good = 0; break; }
                    double dx = p[0] / p[2] - px[c], dy = p[1] / p[2] - py[c]; e += sqrt(dx * dx + dy * dy);
                } else {     /* how far apart in space, for how far from the eye (about screen units, but sound for corners beside the camera too) */
                    double dx = (p[0] - gx[c]) / 500, dy = (p[1] - gy[c]) / 500, dz = p[2] - pz[c], ex = own[c][0] / 500, ey = own[c][1] / 500;
                    double n = 500 / sqrt(ex * ex + ey * ey + own[c][2] * own[c][2] + 1e-9);
                    e += n * sqrt(dx * dx + dy * dy + dz * dz);
                    /* or it goes with the camera (the player's rider and scooter) */
                    double ix = (p[0] - own[c][0]) / 500, iy = (p[1] - own[c][1]) / 500, iz = p[2] - own[c][2];
                    e1 += n * sqrt(ix * ix + iy * iy + iz * iz) + 1;
                    /* or as the one before it in the list */
                    dx -= lr[0] / 500; dy -= lr[1] / 500; dz -= lr[2];
                    e2 += n * sqrt(dx * dx + dy * dy + dz * dz) + 0.25;
                }
            }
            if (!good) continue;
            if (!flat) { if (e1 < e) e = e1; if (e2 < e) e = e2; }
            e /= k;
            { double od = fabs((double)(i - j - off)) * 0.25; e += od > 8 ? 8 : od; }      /* (the list keeps its order, more or less) */
            /* (of equal ones, the first in the order of the list not taken yet) */
            if (e < best - 1e-3f && !(taken[i] >= 0 && cost[i] <= e)) { best = (float)e; bi = i; }
        }
        double sz = 0; for (int c = 0; c < k; c++) { double q = fabs(px[c] - px[0]) + fabs(py[c] - py[0]); if (q > sz) sz = q; }
        double lim = flat ? 60 : 25 + sz * 0.5; if (lim > 120) lim = 120;
        if (!flat) b->nsolid++;
        if (bi >= 0 && best < lim) {
            if (taken[bi] >= 0) { b->match[taken[bi]] = -1; if (!flat) b->nmatched--; }
            taken[bi] = j; cost[bi] = best; b->match[j] = bi; off = bi - j;
            if (!flat) { double p[3]; TwMul(a->M[bi], u[0], v[0], p); lr[0] = p[0] - gx[0]; lr[1] = p[1] - gy[0]; lr[2] = p[2] - pz[0]; b->nmatched++; }
        }
    }
}
/* how the camera moved: the affine map from b's camera space to a's that most polygons follow */
static int TwGlobal(const TwSlot* a, const TwSlot* b, double* G) {
    for (int pass = 0; pass < 5; pass++) {
        double A[4][4] = { { 0 } }, B[4][3] = { { 0 } }; int used = 0;
        for (int j = 0; j < b->n; j++) {
            int i = b->match[j]; if (i < 0 || b->q[j].c[1] < 0) continue;
            int k0 = b->first[j], k = b->first[j + 1] - k0; if (k > 4) k = 4;
            /* by their size on the screen: the world's are big, the rider's own (hundreds of small ones, still in front of the camera) must not decide */
            float ar = 0;
            for (int c = 0; c < k; c++) {
                int d = (c + 1) % k; float x0 = b->vx[k0 + c], y0 = b->vy[k0 + c], x1 = b->vx[k0 + d], y1 = b->vy[k0 + d];
                #define TWC(v, m) (v < -m ? -m : v > m ? m : v)
                x0 = TWC(x0, 800); x1 = TWC(x1, 800); y0 = TWC(y0, 230); y1 = TWC(y1, 230); ar += x0 * y1 - x1 * y0;
            }
            ar = fabsf(ar) * 0.5f; if (ar > 6000) ar = 6000; if (ar < 30) continue;
            for (int c = 0; c < k; c++) {
                double u, v, z, p[3], q[3]; TwUv(&b->q[j], b->vx[k0 + c], b->vy[k0 + c], &u, &v, &z);
                TwMul(b->M[j], u, v, p); TwMul(a->M[i], u, v, q);
                if (p[2] <= 1e-6 || q[2] <= 1e-6) continue;
                double lim = pass == 0 ? 60 : pass == 1 ? 12 : pass == 2 ? 4 : 1.5;
                double g[3]; for (int e = 0; e < 3; e++) g[e] = G[e * 4] * p[0] + G[e * 4 + 1] * p[1] + G[e * 4 + 2] * p[2] + G[e * 4 + 3];
                if (g[2] <= 1e-6) continue;
                double dx = g[0] / g[2] - q[0] / q[2], dy = g[1] / g[2] - q[1] / q[2], lz = 150 * log(g[2] / q[2]), er = sqrt(dx * dx + dy * dy) + fabs(lz);
                if (er > lim) continue;
                double w = ar / (p[2] * p[2]), x[4] = { p[0], p[1], p[2], 1 };
                for (int r = 0; r < 4; r++) { for (int e = 0; e < 4; e++) A[r][e] += w * x[r] * x[e]; for (int e = 0; e < 3; e++) B[r][e] += w * x[r] * q[e]; }
                used++;
            }
        }
        if (used < 24) return pass > 1;
        /* (the scales of x, y, z and 1 are far apart) */
        double sc[4], M[4][7];
        for (int r = 0; r < 4; r++) sc[r] = A[r][r] > 0 ? 1 / sqrt(A[r][r]) : 0;
        for (int r = 0; r < 4; r++) { for (int e = 0; e < 4; e++) M[r][e] = A[r][e] * sc[r] * sc[e] + (r == e ? 1e-9 : 0); for (int e = 0; e < 3; e++) M[r][4 + e] = B[r][e] * sc[r]; }
        for (int c = 0; c < 4; c++) {
            int pv = c; for (int r = c + 1; r < 4; r++) if (fabs(M[r][c]) > fabs(M[pv][c])) pv = r;
            if (pv != c) for (int q = 0; q < 7; q++) { double t = M[c][q]; M[c][q] = M[pv][q]; M[pv][q] = t; }
            double d = M[c][c]; if (fabs(d) < 1e-14) return 0;
            for (int q = 0; q < 7; q++) M[c][q] /= d;
            for (int r = 0; r < 4; r++) if (r != c) { double f = M[r][c]; for (int q = 0; q < 7; q++) M[r][q] -= f * M[c][q]; }
        }
        for (int e = 0; e < 3; e++) for (int r = 0; r < 4; r++) G[e * 4 + r] = M[r][4 + e] * sc[r];
    }
    return 1;
}
static const double kTwId[12] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
/* b after a: everything TwAt needs */
static void TwPair(const TwSlot* a, TwSlot* b) {
    double G[12]; memcpy(G, a->cut ? kTwId : a->G, sizeof G);
    TwPrep(b);
    TwMatch(a, b, G);
    if (TwGlobal(a, b, G)) TwMatch(a, b, G); else memcpy(G, kTwId, sizeof G);
    if (b->nmatched * 2 < b->nsolid) { memcpy(G, kTwId, sizeof G); TwMatch(a, b, G); if (TwGlobal(a, b, G)) TwMatch(a, b, G); else memcpy(G, kTwId, sizeof G); }
    b->cut = b->nsolid > 20 && b->nmatched * 10 < b->nsolid * 4;
    memcpy(b->G, b->cut ? kTwId : G, sizeof G);
    for (int o = 0; o < b->no; o++) b->spin[o] = 0;
    if (!b->cut) TwSpins(a, b, G);
    {   /* test (RB_OBJLOG=<file>): the objects of each frame */
        static int on = -1, fr; static HANDLE lf; char l[300]; DWORD w; fr++;
        if (on < 0) { char p[MAX_PATH]; on = 0; if (GetEnvironmentVariableA("RB_OBJLOG", p, sizeof p)) { lf = CreateFileA(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL); on = 1; } }
        if (on && fr >= 400 && fr < 620) {
            int nm = 0, un = 0, sl = 0, ns = 0, np = 0; for (int j = 0; j < b->n; j++) if (b->q[j].c[1] > 0) { sl++; if (b->id[j]) { nm++; if (b->match[j] < 0) un++; } }
            for (int o = 1; o < b->no; o++) { ns += b->om[o] >= 0; np += b->spin[o] == 1; }
            sprintf(l, "f%d solid %d named %d unpaired %d objects %d paired %d turning %d cut %d f %.1f fit/solid %d/%d%c%c", fr, sl, nm, un, b->no - 1, ns, np, b->cut, b->f, b->nmatched, b->nsolid, 13, 10); WriteFile(lf, l, (DWORD)strlen(l), &w, NULL);
            for (int o = 1; o < b->no; o++) if (b->spin[o] == 1) { sprintf(l, "  turn %d<-%d r %.1f t %.0f %.0f %.0f ang %.2f sc %.3f pb %.1f %.1f %.1f%c%c", o, b->om[o], b->obj[o].r, b->obj[o].t[0], b->obj[o].t[1], b->obj[o].t[2], b->sp[o].ang, b->sp[o].sc, b->sp[o].pb[0], b->sp[o].pb[1], b->sp[o].pb[2], 13, 10); WriteFile(lf, l, (DWORD)strlen(l), &w, NULL); }
        }
    }
    for (int j = 0; j < b->n; j++) {
        b->tw[j] = 0; b->cl[j] = 0;
        int k0 = b->first[j], k = b->first[j + 1] - k0, i = b->match[j], flat = b->q[j].c[1] < 0;
        if (b->cut || !b->ok[j]) continue;
        if (b->id[j] && b->spin[b->ob[j]] == 1) { b->turn[j] = b->ob[j]; b->tw[j] = 1; TwSpinMap(&b->sp[b->ob[j]], b->f, b->M[j], 0, b->MA[j]);
            if (!TwSpinOk(&b->sp[b->ob[j]], b->f, b->M[j], &b->q[j], b->vx + k0, b->vy + k0, k)) b->tw[j] = 2;
            continue; }
        if (i >= 0) memcpy(b->MA[j], a->M[i], sizeof b->MA[j]);
        else if (b->id[j] && b->spin[b->ob[j]] == 2) TwSpinMap(&b->sp[b->ob[j]], b->f, b->M[j], 0, b->MA[j]);
        else if (b->id[j] && b->rep[b->ob[j]] >= 0) {      /* in its place there was another model */
            const TwObj *A = &a->obj[b->rep[b->ob[j]]], *O = &b->obj[b->ob[j]]; double f = b->f, p[3] = { O->t[0] * f, O->t[1] * f, O->t[2] }, q[3] = { A->t[0] * f, A->t[1] * f, A->t[2] };
            for (int e = 0; e < 3; e++) {
                for (int c = 0; c < 3; c++) b->MA[j][e * 3 + c] = G[e * 4] * b->M[j][c] + G[e * 4 + 1] * b->M[j][3 + c] + G[e * 4 + 2] * b->M[j][6 + c];
                b->MA[j][e * 3 + 2] += q[e] - (G[e * 4] * p[0] + G[e * 4 + 1] * p[1] + G[e * 4 + 2] * p[2]);
            }
        }
        else if (flat) continue;
        else {
            /* not there before: back with the camera, and with what its neighbours in the list did more than it */
            double res[3] = { 0 }, u, v, z, p[3], q[3]; int nr = 0;
            TwUv(&b->q[j], b->vx[k0], b->vy[k0], &u, &v, &z); TwMul(b->M[j], u, v, p);
            for (int d = 1; d <= 6 && !nr; d++) for (int sg = -1; sg <= 1; sg += 2) {
                int o = j + d * sg; if (o < 0 || o >= b->n || b->match[o] < 0 || b->q[o].c[1] < 0) continue;
                double po[3], qo[3]; int o0 = b->first[o];
                TwUv(&b->q[o], b->vx[o0], b->vy[o0], &u, &v, &z); TwMul(b->M[o], u, v, po); TwMul(a->M[b->match[o]], u, v, qo);
                if (fabs(po[2] - p[2]) > 0.08 * p[2] || fabs(po[0] - p[0]) + fabs(po[1] - p[1]) > 40 * p[2]) continue;
                for (int e = 0; e < 3; e++) { q[e] = G[e * 4] * po[0] + G[e * 4 + 1] * po[1] + G[e * 4 + 2] * po[2] + G[e * 4 + 3]; res[e] += qo[e] - q[e]; }
                nr++;
            }
            if (nr) for (int e = 0; e < 3; e++) res[e] /= nr;
            for (int e = 0; e < 3; e++) {
                for (int c = 0; c < 3; c++) b->MA[j][e * 3 + c] = G[e * 4] * b->M[j][c] + G[e * 4 + 1] * b->M[j][3 + c] + G[e * 4 + 2] * b->M[j][6 + c];
                b->MA[j][e * 3 + 2] += G[e * 4 + 3] + res[e];
            }
        }
        int same = i >= 0 && (int)(a->first[i + 1] - a->first[i]) == k, a0 = i >= 0 ? (int)a->first[i] : 0, good = 1;
        for (int c = 0; c < k && good; c++) {
            double u, v, z, p[3]; float x = b->vx[k0 + c], y = b->vy[k0 + c];
            TwUv(&b->q[j], x, y, &u, &v, &z); TwMul(b->MA[j], u, v, p);
            double zs = b->q[j].c[1];
            if (z * zs <= 0 || z != z || p[2] != p[2]) { good = 0; break; }
            if (p[2] * zs <= 1e-3 * z * zs) {     /* it was behind the camera: cut there when drawn */
                if (flat) { good = 0; break; }
                b->cl[j] = 1;
                b->bz[k0 + c] = (float)fabs(z); b->az[k0 + c] = (float)p[2]; b->ax[k0 + c] = (float)p[0]; b->ay[k0 + c] = (float)p[1];
                b->bx[k0 + c] = x * b->bz[k0 + c]; b->by[k0 + c] = y * b->bz[k0 + c];
                continue;
            }
            float fx = (float)(p[0] / p[2]), fy = (float)(p[1] / p[2]);
            b->bz[k0 + c] = (float)fabs(z); b->az[k0 + c] = (float)fabs(p[2]);
            if (same) {      /* the corner the game drew there (shared corners stay shared) */
                float ax = a->vx[a0 + c], ay = a->vy[a0 + c];
                float tol = 3 + 0.02f * (fabsf(ax) + fabsf(ay));      /* (beside the camera a unit is little) */
                if (fabsf(ax - fx) < tol && fabsf(ay - fy) < tol) { fx = ax; fy = ay; } else b->cl[j] = 1;
            }
            float ra = b->az[k0 + c] / b->bz[k0 + c];
            if (ra > 2 || ra < 0.5f) { if (same && fabsf(a->vx[a0 + c] - x) < 40 && fabsf(a->vy[a0 + c] - y) < 40) { fx = a->vx[a0 + c]; fy = a->vy[a0 + c]; b->az[k0 + c] = b->bz[k0 + c]; } }
            if (flat && fabsf(fx - x) > 250 && fabsf(x) < 400 && fabsf(y) < 260) { good = 0; break; }        /* (a jump across the screen is not a movement) */
            b->ax[k0 + c] = fx * b->az[k0 + c]; b->ay[k0 + c] = fy * b->az[k0 + c];
            b->bx[k0 + c] = x * b->bz[k0 + c]; b->by[k0 + c] = y * b->bz[k0 + c];
        }
        b->tw[j] = (unsigned char)good; if (!same) b->cl[j] = 1;
    }
}
/* What is gone in b because it left the picture (the game leaves out what is beside or behind the
   camera) is still in it between the two: kept, moved on with the camera and its neighbours. */
static void TwGone(const TwSlot* a, TwSlot* b) {
    static int rev[TW_MAXP]; double L[9] = { b->G[0], b->G[1], b->G[2], b->G[4], b->G[5], b->G[6], b->G[8], b->G[9], b->G[10] }, I[9], G[12];
    int np = b->n; unsigned nv = b->first[b->n];
    b->ng = 0; if (b->cut || a->n == 0 || !TwInv(L, I)) return;
    for (int r = 0; r < 3; r++) { for (int c = 0; c < 3; c++) G[r * 4 + c] = I[r * 3 + c]; G[r * 4 + 3] = -(I[r * 3] * b->G[3] + I[r * 3 + 1] * b->G[7] + I[r * 3 + 2] * b->G[11]); }
    static short to[TWO_MAX]; for (int o = 0; o < a->no; o++) to[o] = -1;
    for (int o = 0; o < b->no; o++) if (b->om[o] >= 0 && b->spin[o] == 1) to[b->om[o]] = (short)o;
    for (int i = 0; i < a->n; i++) rev[i] = -1;
    for (int j = 0; j < b->n; j++) if (b->match[j] >= 0) rev[b->match[j]] = j;
    for (int i = 0; i < a->n; i++) {
        int rj = rev[i]; if (rj >= 0 && (!b->cl[rj] || !b->tw[rj])) continue;      /* (cut differently the frame before: what it had then is drawn too) */
        if (!a->ok[i] || a->mode[i] != 0 || a->q[i].c[1] <= 0) continue;
        int k0 = a->first[i], k = a->first[i + 1] - k0; if (np >= TW_MAXP - 1 || nv + k > TW_MAXV) break;
        if (a->id[i] && b->gonea[a->ob[i]]) continue;
        if (a->id[i] && to[a->ob[i]] >= 0) {      /* a face of something turning, gone round the back (or about to come) */
            int o = to[a->ob[i]];
            TwSpinMap(&b->sp[o], b->f, a->M[i], 1, b->M[np]);
            if (!TwSpinOk(&b->sp[o], b->f, b->M[np], &a->q[i], a->vx + k0, a->vy + k0, k)) continue;
            for (int c = 0; c < k; c++) { b->vx[nv + c] = a->vx[k0 + c]; b->vy[nv + c] = a->vy[k0 + c]; }
            b->q[np] = a->q[i]; b->mode[np] = 0; b->first[np] = nv; memcpy(b->MA[np], a->M[i], sizeof b->MA[np]); b->tw[np] = 1; b->ok[np] = 1; b->match[np] = -1; b->turn[np] = (unsigned short)o; b->id[np] = a->id[i]; b->ob[np] = (unsigned short)o;
            nv += k; np++; b->first[np] = nv; continue;
        }
        double u, v, z, p[3], q[3], res[3] = { 0 }; int nr = 0, out = 0, inA = 0;
        TwUv(&a->q[i], a->vx[k0], a->vy[k0], &u, &v, &z); TwMul(a->M[i], u, v, p);
        for (int d = 1; d <= 6 && !nr; d++) for (int sg = -1; sg <= 1; sg += 2) {
            int o = i + d * sg; if (o < 0 || o >= a->n || rev[o] < 0 || a->q[o].c[1] < 0) continue;
            double po[3], qo[3]; int o0 = a->first[o];
            TwUv(&a->q[o], a->vx[o0], a->vy[o0], &u, &v, &z); TwMul(a->M[o], u, v, po); TwMul(b->M[rev[o]], u, v, qo);
            if (fabs(po[2] - p[2]) > 0.08 * p[2] || fabs(po[0] - p[0]) + fabs(po[1] - p[1]) > 40 * p[2]) continue;
            for (int e = 0; e < 3; e++) { q[e] = G[e * 4] * po[0] + G[e * 4 + 1] * po[1] + G[e * 4 + 2] * po[2] + G[e * 4 + 3]; res[e] += qo[e] - q[e]; }
            nr++;
        }
        if (nr) for (int e = 0; e < 3; e++) res[e] /= nr;
        for (int e = 0; e < 3; e++) {
            for (int c = 0; c < 3; c++) b->M[np][e * 3 + c] = G[e * 4] * a->M[i][c] + G[e * 4 + 1] * a->M[i][3 + c] + G[e * 4 + 2] * a->M[i][6 + c];
            b->M[np][e * 3 + 2] += G[e * 4 + 3] + res[e];
        }
        if (rj >= 0) memcpy(b->M[np], b->M[rj], sizeof b->M[np]);
        for (int c = 0; c < k; c++) {
            double r[3]; float x = a->vx[k0 + c], y = a->vy[k0 + c];
            TwUv(&a->q[i], x, y, &u, &v, &z); TwMul(b->M[np], u, v, r);
            if (!(z > 0) || r[2] != r[2]) { out = -1; break; }
            b->az[nv + c] = (float)z; b->ax[nv + c] = (float)(x * z); b->ay[nv + c] = (float)(y * z);
            b->bz[nv + c] = (float)r[2]; b->bx[nv + c] = (float)r[0]; b->by[nv + c] = (float)r[1];
            b->vx[nv + c] = x; b->vy[nv + c] = y;
            if (r[2] <= 0.002 * z || fabs(r[0]) > r[2] * a->xmax || fabs(r[1]) > r[2] * a->ymax) out = 1;
            if (fabsf(x) < a->xmax && fabsf(y) < a->ymax) inA = 1;
        }
        (void)inA; if (out < 0 || (out == 0 && rj < 0)) continue;
        b->q[np] = a->q[i]; b->mode[np] = 0; b->first[np] = nv; memcpy(b->MA[np], a->M[i], sizeof b->MA[np]); b->tw[np] = 1; b->ok[np] = 1; b->match[np] = -1;
        nv += k; np++; b->first[np] = nv;
    }
    b->ng = np - b->n;
}
/* polygon j of b at t (0 the frame before, 1 its own): planes into o, corners into x, y (their number back) */
static int TwAt(const TwSlot* b, int j, double t, NatPoly* o, float* x, float* y) {
    int k0 = b->first[j], k = b->first[j + 1] - k0;
    *o = b->q[j];
    for (int c = 0; c < k; c++) { x[c] = b->vx[k0 + c]; y[c] = b->vy[k0 + c]; }
    if (j >= b->n && t >= 1) return 0;
    if (t < 1 && b->tw[j] == 2) return 0;
    if (t >= 1 || !b->tw[j]) return k;
    double m[9], r[9], z0 = b->q[j].c[1];
    double X[64], Y[64], Z[64], zm = 0; int behind = 0;
    if (b->turn[j]) {
        TwSpinAt(&b->sp[b->turn[j]], b->f, b->M[j], t, m);
        if (TwDet(m) * TwDet(j >= b->n ? b->MA[j] : b->M[j]) <= 0 || !TwInv(m, r)) return 0;      /* seen from behind */
        for (int c = 0; c < k; c++) { double u, v, z, p[3]; TwUv(&b->q[j], x[c], y[c], &u, &v, &z); TwMul(m, u, v, p); X[c] = p[0]; Y[c] = p[1]; Z[c] = p[2]; if (p[2] > zm) zm = p[2]; }
    } else {
    for (int e = 0; e < 9; e++) m[e] = b->MA[j][e] + (b->M[j][e] - b->MA[j][e]) * t;
    if (!TwInv(m, r)) return k;
    for (int c = 0; c < k; c++) {
        double zb = b->bz[k0 + c];
        X[c] = b->ax[k0 + c] * (1 - t) + b->bx[k0 + c] * t; Y[c] = b->ay[k0 + c] * (1 - t) + b->by[k0 + c] * t; Z[c] = b->az[k0 + c] * (1 - t) + zb * t;
        if (Z[c] > zm) zm = Z[c];
    }
    }
    zm *= 0.002; if (zm <= 0) return 0;
    for (int c = 0; c < k; c++) if (Z[c] < zm) behind = 1;
    if (!behind) for (int c = 0; c < k; c++) { x[c] = (float)(X[c] / Z[c]); y[c] = (float)(Y[c] / Z[c]); }
    else {
        int n = 0;
        for (int c = 0; c < k && n < 62; c++) {
            int d = (c + 1) % k;
            if (Z[c] >= zm) { x[n] = (float)(X[c] / Z[c]); y[n] = (float)(Y[c] / Z[c]); n++; }
            if ((Z[c] >= zm) != (Z[d] >= zm)) { double f = (zm - Z[c]) / (Z[d] - Z[c]); x[n] = (float)((X[c] + (X[d] - X[c]) * f) / zm); y[n] = (float)((Y[c] + (Y[d] - Y[c]) * f) / zm); n++; }
        }
        k = n;
    }
    o->b[1] = (float)(r[0] * z0); o->b[0] = (float)(r[1] * z0); o->c[0] = (float)(r[2] * z0);
    o->a[1] = (float)(r[3] * z0); o->a[0] = (float)(r[4] * z0); o->b[2] = (float)(r[5] * z0);
    o->a[3] = (float)(r[6] * z0); o->a[2] = (float)(r[7] * z0); o->b[3] = (float)(r[8] * z0);
    return k;
}
