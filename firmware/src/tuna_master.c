/* SPDX-License-Identifier: GPL-3.0-only */
/* TUNA's mix bus (fx.c mix_block, FELUCCA_TUNA): the whole band, dry and wet, once a block, before MASTER, so the
 * sound does not change with the knob; the limiter and the soft clip stay after it.
 *   ROOM   the first reflections of a small room, stereo (six a side, 7 to 38 ms), from the dry mix over its bass: the
 *          band in one place, ahead of the long hall (Tuna is mono without it); its level follows
 *          the REVERB page's SEND (0: none)
 *   EQ     fixed: about 1 dB out round 300 Hz (more would thin the strings and the piano), about 2.5 dB more air on top
 *   GLUE   a compressor (MASTER's GLUE: OFF, SOFT, FULL), left and right together, a soft knee into 2:1, some 20 ms of
 *          attack (a stroke passes), 190 ms of release; it listens over the bass, so the
 *          bass does not pump the band; its make-up gain fixed
 * Integers only (the audio ISR) */
#define TUM_LEN 2048u
/* the room's line: the start of the SLICER's recordings (slicer.c sl_buf), which Tuna never makes (sl_lent) */
typedef char tum_line_fits[TUM_LEN <= NTRK * SL_LEN ? 1 : -1];
#define tum_line (&sl_buf[0][0])
static volatile uint8_t tum_glue, tum_room;             /* GLUE 0..2, ROOM 0..100 (tuna_fw.c) */
static struct {
    uint32_t w;
    int32_t hp, rl, rr, rg;                             /* the room: its low cut, its top's tumping, its level now */
    int32_t a[2], b[2], t[2];                           /* the EQ's one-poles a side (Q4) */
    int32_t kl, env, g;                                 /* the compressor: its low cut, the level it hears, its gain Q12 */
} tum = {.g = 4096};
static const uint16_t TUM_TL[6] = {331, 547, 811, 1063, 1381, 1663}, TUM_TR[6] = {397, 613, 743, 1151, 1297, 1613};
static const int16_t TUM_TG[6] = {13000, -11000, 9500, 8000, -6500, 5000};      /* Q15 */

static uint32_t tum_isqrt(uint32_t x)
{
    uint32_t r = 0, b = 1u << 30;
    while (b > x)
        b >>= 2;
    for (; b; b >>= 2) {
        if (x >= r + b) {
            x -= r + b;
            r = (r >> 1) + b;
        } else {
            r >>= 1;
        }
    }
    return r;
}

/* the gain (Q12) at level e: sqrt(T / (T + e)), the make-up on top */
static int32_t tum_gain(uint32_t e)
{
    static const uint16_t T[3] = {0, 6000, 2600}, UP[3] = {4096, 5650, 7200};
    uint32_t k = tum_glue > 2u ? 2u : tum_glue, t = T[k];
    if (!k)
        return 4096;
    if (e > 65535u)
        e = 65535u;
    return (int32_t)((tum_isqrt(((t << 15) / (t + e)) << 15) * UP[k]) >> 15);
}

/* l, r: the dry mix; wet: the buses, the same to both; the result in l and r, wet cleared */
static __attribute__((noinline)) void tum_block(int32_t *l, int32_t *r, int32_t *wet_, uint32_t n)
{
    uint32_t i, k, sum = 0, room = tum_room;
    int32_t g = tum.g, dg, rt = (int32_t)(room < 30u ? room * 656u : 19680u + (room - 30u) * 187u);   /* Q15 */
    tum.rg += (rt - tum.rg) / 16;
    if (rt - tum.rg < 16 && tum.rg - rt < 16)
        tum.rg = rt;
    for (i = 0; i < n; i++) {
        int32_t x = (l[i] + r[i]) >> 1, y[2], el = 0, er = 0, c;
        tum.hp += ((x << 4) - tum.hp) >> 5;             /* (~220 Hz) */
        tum_line[tum.w & (TUM_LEN - 1u)] = (int16_t)clamp((x - (tum.hp >> 4)) >> 1, -32767, 32767);
        for (k = 0; k < 6u; k++) {
            el += tum_line[(tum.w - TUM_TL[k]) & (TUM_LEN - 1u)] * TUM_TG[k] >> 14;
            er += tum_line[(tum.w - TUM_TR[k]) & (TUM_LEN - 1u)] * TUM_TG[k] >> 14;
        }
        tum.w++;
        tum.rl += ((el << 4) - tum.rl) >> 1;            /* (~5 kHz: walls, not mirrors) */
        tum.rr += ((er << 4) - tum.rr) >> 1;
        y[0] = l[i] + wet_[i] + mulq16(tum.rl >> 4, (uint32_t)tum.rg << 1);
        y[1] = r[i] + wet_[i] + mulq16(tum.rr >> 4, (uint32_t)tum.rg << 1);
        for (k = 0; k < 2u; k++) {
            int32_t v = y[k] << 4;
            tum.a[k] += mulq16(v - tum.a[k], 5367u);    /* 600 Hz */
            tum.b[k] += mulq16(v - tum.b[k], 1385u);    /* 150 Hz: between them the low-mids */
            tum.t[k] += mulq16(v - tum.t[k], 41368u);   /* 7 kHz */
            v += mulq16(v - tum.t[k], 26000u) - mulq16(tum.a[k] - tum.b[k], 11500u);
            y[k] = v >> 4;
        }
        c = (y[0] + y[1]) >> 1;
        tum.kl += ((c << 4) - tum.kl) >> 6;             /* (~110 Hz) */
        c -= tum.kl >> 4;
        sum += (uint32_t)(c < 0 ? -c : c);
        l[i] = y[0];
        r[i] = y[1];
        wet_[i] = 0;
    }
    {   /* the level, a block at a time (Q8), and the gain gliding over the block to where it asks */
        int32_t e = (int32_t)((sum / n) << 8), d = e - tum.env;
        tum.env += d > 0 ? d >> 5 : d >> 8;
        tum.g = tum_gain((uint32_t)tum.env >> 8);
    }
    dg = ((tum.g - g) * 256) / (int32_t)n;
    if (g == 4096 && !dg)
        return;                                         /* (GLUE OFF) */
    for (i = 0; i < n; i++) {
        int32_t q = g + ((dg * (int32_t)(i + 1u)) >> 8);
        l[i] = ((l[i] >> 3) * q) >> 9;
        r[i] = ((r[i] >> 3) * q) >> 9;
    }
}
