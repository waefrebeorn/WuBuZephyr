/*
 * zephyr.c -- Zephyr-HD core: FFT, STFT/ISTFT, band resize, chroma, codec.
 * Pure C11 + libm. See zephyr.h for the layout contract.
 */
#include "zephyr.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ZY_PI 3.14159265358979323846f
#define ZY_DB_RANGE 140.0f
#define ZY_LEGACY_TOPDB 80.0f
#define ZY_SIDE_W 16
#define ZY_BARS 10
#define ZY_HEADER_H 16
#define ZY_CHROMA_BAR 1

/* ---------------- utilities ---------------- */

static float clampf(float x, float a, float b) { return x < a ? a : (x > b ? b : x); }

static void *xmalloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) { fprintf(stderr, "xmalloc: out of memory (%zu bytes)\n", n); exit(1); } return p; }

/* ---------------- FFT (iterative radix-2) ---------------- */

/* per-size FFT tables: bit-reversal indices + forward twiddles e^{-2pi i k/n}.
   Replaces both the bit-reversal walk and the multiplicative twiddle
   recurrence (2 saved mults/butterfly, no recurrence drift). */
typedef struct { int n; int *rev; float *ct, *st; } ZFFT;
static ZFFT *zy_fftc = 0;
static int zy_fftc_n = 0, zy_fftc_cap = 0;
static const ZFFT *zy_fft_tab(int n)
{
    for (int s = 0; s < zy_fftc_n; ++s) if (zy_fftc[s].n == n) return &zy_fftc[s];
    if (zy_fftc_n == zy_fftc_cap) { /* growable cache: fixed 8 silently lost the no-drift property (audit #6) */
        zy_fftc_cap = zy_fftc_cap ? zy_fftc_cap * 2 : 8;
        zy_fftc = (ZFFT *)realloc(zy_fftc, sizeof(ZFFT) * (size_t)zy_fftc_cap);
        if (!zy_fftc) return 0;
        for (int s = zy_fftc_n; s < zy_fftc_cap; ++s) zy_fftc[s].n = 0;
    }
    for (int s = 0; s < zy_fftc_cap; ++s) {
        if (zy_fftc[s].n == 0) {
            if (s >= zy_fftc_n) zy_fftc_n = s + 1;
            ZFFT *T = &zy_fftc[s];
            T->n = n;
            T->rev = (int *)xmalloc(sizeof(int) * (size_t)n);
            T->ct = (float *)xmalloc(sizeof(float) * (size_t)(n / 2 + 1));
            T->st = (float *)xmalloc(sizeof(float) * (size_t)(n / 2 + 1));
            int bits = 0; while ((1 << bits) < n) bits++;
            for (int i = 0; i < n; ++i) {
                int r = 0;
                for (int b = 0; b < bits; ++b) if (i & (1 << b)) r |= 1 << (bits - 1 - b);
                T->rev[i] = r;
            }
            for (int k = 0; k <= n / 2; ++k) {
                double ang = -2.0 * 3.14159265358979323846 * (double)k / (double)n;
                T->ct[k] = (float)cos(ang); T->st[k] = (float)sin(ang);
            }
            return T;
        }
    }
    return NULL;
}

void zy_fft_run(float *re, float *im, int n, int inverse) /* row129: exported for rectify deblur search */
{
    const ZFFT *T = (n >= 4 && (n & (n - 1)) == 0) ? zy_fft_tab(n) : NULL;
    if (!T) {
        /* non-power-of-two fallback (unused by current callers) */
        for (int i = 1, j = 0; i < n; ++i) {
            int bit = n >> 1;
            for (; j & bit; bit >>= 1) j ^= bit;
            j ^= bit;
            if (i < j) { float t; t = re[i]; re[i] = re[j]; re[j] = t; t = im[i]; im[i] = im[j]; im[j] = t; }
        }
    } else {
        for (int i = 0; i < n; ++i) {
            int j = T->rev[i];
            if (i < j) {
                float t;
                t = re[i]; re[i] = re[j]; re[j] = t;
                t = im[i]; im[i] = im[j]; im[j] = t;
            }
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        int stride = n / len;
        for (int i = 0; i < n; i += len) {
            for (int k = 0; k < len / 2; ++k) {
                float cwr, cwi;
                if (T) { int idx = k * stride; cwr = T->ct[idx]; cwi = inverse ? -T->st[idx] : T->st[idx]; }
                else { float ang = 2.0f * (float)ZY_PI / (float)len * (inverse ? 1.0f : -1.0f) * (float)k; cwr = cosf(ang); cwi = sinf(ang); }
                int a = i + k, b = i + k + len / 2;
                float vr = re[b] * cwr - im[b] * cwi;
                float vi = re[b] * cwi + im[b] * cwr;
                re[b] = re[a] - vr; im[b] = im[a] - vi;
                re[a] += vr;        im[a] += vi;
            }
        }
    }
    if (inverse) {
        float s = 1.0f / (float)n;
        for (int i = 0; i < n; ++i) { re[i] *= s; im[i] *= s; }
    }
}

static float zy_wrap_pi(float a)
{
    const float PI = 3.14159265358979f;
    a = fmodf(a + PI, 2.0f * PI);
    if (a < 0.0f) a += 2.0f * PI;
    return a - PI;
}


/* ---------------- separable resize (area down / bilinear up) ----------------
 * src: rows_src x cols_src floats (row-major). dst: rows_dst x cols_dst.
 * Downscale uses exact area averaging (matches skimage resize anti_aliasing
 * closely enough for a codec whose decoder uses the symmetric operation);
 * upscale uses bilinear. The pair is consistent: decode(encode(x)) is stable. */
/* Hilbert-fold tier (gate 4096): feature-plane cells reordered by
   Hilbert curve rank (cell-level, exact bijection via sort). Encode:
   dst[d] = src[perm[d]]; decode inverts. Locality: curve-adjacent cells
   become row-adjacent (JPEG/DCT friendly, art tier). */
static unsigned zy_hilbert_xy2d(int n, int x, int y)
{
    unsigned d = 0;
    for (int s = n / 2; s > 0; s /= 2) {
        int rx = (x & s) ? 1 : 0, ry = (y & s) ? 1 : 0;
        d += (unsigned)(s * s) * (unsigned)((rx * 3) ^ ry);
        if (!ry) {
            if (rx) { x = s - 1 - x; y = s - 1 - y; }
            int tmp = x; x = y; y = tmp;
        }
    }
    return d;
}

static int zy_cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y ? 1 : 0;
}

static int *zy_hilbert_perm(int bh, int feat_w)
{
    size_t n = (size_t)bh * (size_t)feat_w;
    uint64_t *keys = (uint64_t *)malloc(sizeof(uint64_t) * n);
    int *perm = (int *)malloc(sizeof(int) * n);
    if (!keys || !perm) { free(keys); free(perm); return NULL; }
    int S = 1;
    while (S < feat_w || S < bh) S *= 2;
    for (int r = 0; r < bh; ++r)
        for (int tt = 0; tt < feat_w; ++tt) {
            uint64_t d = zy_hilbert_xy2d(S, tt, r);
            keys[(size_t)r * feat_w + tt] = (d << 32) | (uint32_t)((size_t)r * feat_w + tt);
        }
    qsort(keys, n, sizeof(uint64_t), zy_cmp_u64);
    for (size_t i = 0; i < n; ++i) perm[i] = (int)(keys[i] & 0xffffffffu);
    free(keys);
    return perm;
}

static void zy_perm_apply(float *plane, const int *perm, size_t n, int inverse)
{
    float *tmp = (float *)malloc(sizeof(float) * n);
    if (!tmp) return;
    if (!inverse) {
        for (size_t i = 0; i < n; ++i) tmp[i] = plane[perm[i]];
    } else {
        for (size_t i = 0; i < n; ++i) tmp[perm[i]] = plane[i];
    }
    memcpy(plane, tmp, sizeof(float) * n);
    free(tmp);
}

static void resize2d(const float *src, int rs, int cs, float *dst, int rd, int cd)
{
    float *tmp = (float *)xmalloc(sizeof(float) * (size_t)rs * (size_t)cd);
    if (!tmp) return;
    /* horizontal pass: cs -> cd */
    for (int r = 0; r < rs; ++r) {
        const float *srow = src + (size_t)r * cs;
        float *drow = tmp + (size_t)r * cd;
        if (cd <= cs) {
            for (int c = 0; c < cd; ++c) {
                float x0 = (float)c * cs / cd, x1 = (float)(c + 1) * cs / cd;
                float acc = 0.0f, wsum = 0.0f;
                for (int s = (int)floorf(x0); s < (int)ceilf(x1) && s < cs; ++s) {
                    float w = fminf(x1, (float)s + 1.0f) - fmaxf(x0, (float)s);
                    if (w > 0.0f) { acc += srow[s] * w; wsum += w; }
                }
                drow[c] = wsum > 0.0f ? acc / wsum : 0.0f;
            }
        } else {
            for (int c = 0; c < cd; ++c) {
                float x = ((float)c + 0.5f) * cs / cd - 0.5f;
                int s0 = (int)floorf(x);
                float frac = x - (float)s0;
                int sa = s0 < 0 ? 0 : (s0 >= cs ? cs - 1 : s0);
                int sb = s0 + 1 < 0 ? 0 : (s0 + 1 >= cs ? cs - 1 : s0 + 1);
                drow[c] = srow[sa] * (1.0f - frac) + srow[sb] * frac;
            }
        }
    }
    /* vertical pass: rs -> rd */
    if (rd <= rs) {
        for (int c = 0; c < cd; ++c) {
            for (int r = 0; r < rd; ++r) {
                float y0 = (float)r * rs / rd, y1 = (float)(r + 1) * rs / rd;
                float acc = 0.0f, wsum = 0.0f;
                for (int s = (int)floorf(y0); s < (int)ceilf(y1) && s < rs; ++s) {
                    float w = fminf(y1, (float)s + 1.0f) - fmaxf(y0, (float)s);
                    if (w > 0.0f) { acc += tmp[(size_t)s * cd + c] * w; wsum += w; }
                }
                dst[(size_t)r * cd + c] = wsum > 0.0f ? acc / wsum : 0.0f;
            }
        }
    } else {
        for (int c = 0; c < cd; ++c) {
            for (int r = 0; r < rd; ++r) {
                float y = ((float)r + 0.5f) * rs / rd - 0.5f;
                int s0 = (int)floorf(y);
                float frac = y - (float)s0;
                int sa = s0 < 0 ? 0 : (s0 >= rs ? rs - 1 : s0);
                int sb = s0 + 1 < 0 ? 0 : (s0 + 1 >= rs ? rs - 1 : s0 + 1);
                dst[(size_t)r * cd + c] = tmp[(size_t)sa * cd + c] * (1.0f - frac) +
                                          tmp[(size_t)sb * cd + c] * frac;
            }
        }
    }
    free(tmp);
}

/* ---------------- STFT / ISTFT (Hann, zero center pad like librosa) ---------------- */

typedef struct {
    float *mag;    /* bins x frames */
    float *sinp;   /* sin(phase) */
    float *cosp;   /* cos(phase) */
    int bins, frames;
} Spec;

static void spec_free(Spec *s) { free(s->mag); free(s->sinp); free(s->cosp); memset(s, 0, sizeof *s); }

static void hann_window(float *w, int n)
{
    for (int i = 0; i < n; ++i) w[i] = 0.5f - 0.5f * cosf(2.0f * ZY_PI * (float)i / (float)(n - 1));
}

static int stft_run(const float *y, size_t len, int n_fft, int hop, Spec *sp)
{
    int bins = n_fft / 2 + 1;
    int frames = 1 + (int)(len / (size_t)hop);
    sp->mag = (float *)xmalloc(sizeof(float) * (size_t)bins * (size_t)frames);
    sp->sinp = (float *)xmalloc(sizeof(float) * (size_t)bins * (size_t)frames);
    sp->cosp = (float *)xmalloc(sizeof(float) * (size_t)bins * (size_t)frames);
    float *win = (float *)xmalloc(sizeof(float) * n_fft);
    float *re = (float *)xmalloc(sizeof(float) * n_fft);
    float *im = (float *)xmalloc(sizeof(float) * n_fft);
    if (!sp->mag || !sp->sinp || !sp->cosp || !win || !re || !im) {
        free(win); free(re); free(im); spec_free(sp); return -1;
    }
    hann_window(win, n_fft);
    int pad = n_fft / 2;
    for (int f = 0; f < frames; ++f) {
        for (int i = 0; i < n_fft; ++i) {
            long idx = (long)f * hop - pad + i;
            float v = (idx >= 0 && (size_t)idx < len) ? y[idx] : 0.0f;
            re[i] = v * win[i]; im[i] = 0.0f;
        }
        zy_fft_run(re, im, n_fft, 0);
        for (int b = 0; b < bins; ++b) {
            float r = re[b], ii = im[b];
            float m = sqrtf(r * r + ii * ii);
            size_t o = (size_t)b * frames + f;
            sp->mag[o] = m;
            if (m > 0.0f) { float inv = 1.0f / m; sp->sinp[o] = ii * inv; sp->cosp[o] = r * inv; }
            else { sp->sinp[o] = 0.0f; sp->cosp[o] = 1.0f; }
        }
    }
    sp->bins = bins; sp->frames = frames;
    free(win); free(re); free(im);
    return 0;
}

/* STFT with EXACT frame placement: frame f centered at round(f*(len-1)/(frames-1)).
 * frames == image columns, so no time-axis resize (phase-safe) and no warp. */
static int stft_run_map(const float *y, size_t len, int n_fft, int frames, Spec *sp)
{
    int bins = n_fft / 2 + 1;
    sp->mag = (float *)xmalloc(sizeof(float) * (size_t)bins * (size_t)frames);
    sp->sinp = (float *)xmalloc(sizeof(float) * (size_t)bins * (size_t)frames);
    sp->cosp = (float *)xmalloc(sizeof(float) * (size_t)bins * (size_t)frames);
    float *win = (float *)xmalloc(sizeof(float) * n_fft);
    float *re = (float *)xmalloc(sizeof(float) * n_fft);
    float *im = (float *)xmalloc(sizeof(float) * n_fft);
    if (!sp->mag || !sp->sinp || !sp->cosp || !win || !re || !im) {
        free(win); free(re); free(im); spec_free(sp); return -1;
    }
    hann_window(win, n_fft);
    int pad = n_fft / 2;
    for (int f = 0; f < frames; ++f) {
        long center = frames > 1 ? lround((double)f * (double)(len - 1) / (double)(frames - 1)) : 0;
        for (int i = 0; i < n_fft; ++i) {
            long idx = center - pad + i;
            float v = (idx >= 0 && (size_t)idx < len) ? y[idx] : 0.0f;
            re[i] = v * win[i]; im[i] = 0.0f;
        }
        zy_fft_run(re, im, n_fft, 0);
        for (int b = 0; b < bins; ++b) {
            float r = re[b], ii = im[b];
            float m = sqrtf(r * r + ii * ii);
            size_t o = (size_t)b * frames + f;
            sp->mag[o] = m;
            if (m > 0.0f) { float inv = 1.0f / m; sp->sinp[o] = ii * inv; sp->cosp[o] = r * inv; }
            else { sp->sinp[o] = 0.0f; sp->cosp[o] = 1.0f; }
        }
    }
    sp->bins = bins; sp->frames = frames;
    free(win); free(re); free(im);
    return 0;
}

/* ISTFT inverse of stft_run_map: frame f splatted at its exact fractional position. */
static int istft_run_map(const Spec *sp, int n_fft, size_t out_len, float *out)
{
    int bins = sp->bins, frames = sp->frames;
    float *win = (float *)xmalloc(sizeof(float) * n_fft);
    float *re = (float *)xmalloc(sizeof(float) * n_fft);
    float *im = (float *)xmalloc(sizeof(float) * n_fft);
    float *env = (float *)calloc(out_len, sizeof(float));
    if (!win || !re || !im || !env) { free(win); free(re); free(im); free(env); return -1; }
    hann_window(win, n_fft);
    memset(out, 0, sizeof(float) * out_len);
    int pad = n_fft / 2;
    for (int f = 0; f < frames; ++f) {
        double center = frames > 1 ? (double)f * (double)(out_len - 1) / (double)(frames - 1) : 0.0;
        double startpos = center - (double)pad;
        for (int b = 0; b < bins; ++b) {
            size_t o = (size_t)b * frames + f;
            float m = sp->mag[o];
            float ph = atan2f(sp->sinp[o], sp->cosp[o]);
            re[b] = m * cosf(ph); im[b] = m * sinf(ph);
        }
        for (int b = bins; b < n_fft; ++b) { re[b] = 0.0f; im[b] = 0.0f; }
        for (int b = 1; b < n_fft / 2; ++b) { re[n_fft - b] = re[b]; im[n_fft - b] = -im[b]; }
        zy_fft_run(re, im, n_fft, 1);
        for (int i = 0; i < n_fft; ++i) {
            double pos = startpos + (double)i;
            long base = (long)floor(pos);
            float frac = (float)(pos - (double)base);
            float v = re[i] * win[i];
            float e = win[i] * win[i];
            if (base >= 0 && (size_t)base < out_len) { out[base] += v * (1.0f - frac); env[base] += e * (1.0f - frac); }
            if (base + 1 >= 0 && (size_t)(base + 1) < out_len) { out[base + 1] += v * frac; env[base + 1] += e * frac; }
        }
    }
    for (size_t i = 0; i < out_len; ++i)
        if (env[i] > 1e-10f) out[i] /= env[i];
    free(win); free(re); free(im); free(env);
    return 0;
}

static int istft_run(const Spec *sp, int n_fft, int hop, size_t out_len, float *out)
{
    int bins = sp->bins, frames = sp->frames;
    float *win = (float *)xmalloc(sizeof(float) * n_fft);
    float *re = (float *)xmalloc(sizeof(float) * n_fft);
    float *im = (float *)xmalloc(sizeof(float) * n_fft);
    float *env = (float *)calloc(out_len, sizeof(float));
    if (!win || !re || !im || !env) { free(win); free(re); free(im); free(env); return -1; }
    hann_window(win, n_fft);
    memset(out, 0, sizeof(float) * out_len);
    int pad = n_fft / 2;
    for (int f = 0; f < frames; ++f) {
        for (int b = 0; b < bins; ++b) {
            size_t o = (size_t)b * frames + f;
            float m = sp->mag[o];
            float ph = atan2f(sp->sinp[o], sp->cosp[o]);
            re[b] = m * cosf(ph); im[b] = m * sinf(ph);
        }
        for (int b = bins; b < n_fft; ++b) { re[b] = 0.0f; im[b] = 0.0f; }
        /* Hermitian completion for real output */
        for (int b = 1; b < n_fft / 2; ++b) { re[n_fft - b] = re[b]; im[n_fft - b] = -im[b]; }
        zy_fft_run(re, im, n_fft, 1);
        for (int i = 0; i < n_fft; ++i) {
            long idx = (long)f * hop - pad + i;
            if (idx < 0 || (size_t)idx >= out_len) continue;
            out[idx] += re[i] * win[i];
            env[idx] += win[i] * win[i];
        }
    }
    for (size_t i = 0; i < out_len; ++i)
        if (env[i] > 1e-10f) out[i] /= env[i];
    free(win); free(re); free(im); free(env);
    return 0;
}


/* Griffin-Lim polish: make (mag, stored phase) STFT-consistent. */
static void gl_polish(Spec *sp, int n_fft, int hop, size_t len, int iters, int use_map)
{
    size_t cap = len + (size_t)n_fft;
    float *y = (float *)xmalloc(sizeof(float) * cap);
    if (!y) return;
    {   /* if stored phase is (near-)zero everywhere, seed pseudo-random phase:
           GL from exact-zero phase never leaves the impulse-train manifold. */
        double pz = 0.0; size_t nn = (size_t)sp->bins * (size_t)sp->frames;
        for (size_t i = 0; i < nn; ++i) pz += fabsf(sp->sinp[i]) + fabsf(sp->cosp[i]);
        if (pz < 1e-6 * (double)(nn ? nn : 1)) {
            uint32_t s = 2463534242u;
            for (int b = 0; b < sp->bins; ++b)
                for (int f = 0; f < sp->frames; ++f) {
                    s ^= s << 13; s ^= s >> 17; s ^= s << 5;
                    float ph = (float)(s % 628318u) / 100000.0f;
                    size_t o = (size_t)b * sp->frames + f;
                    sp->sinp[o] = sinf(ph) * 0.0f + sinf(ph); sp->cosp[o] = cosf(ph);
                }
        }
    }
    /* seed: one ISTFT from the initial phase, then project magnitude back.
       With zero stored phase this yields a consistent-magnitude starting
       waveform (all-zero phase ISTFTs to an impulse train whose STFT
       magnitude is smeared -- GL cannot recover from that alone). */
    /* early stop: GL error plateaus long before 64 iters on composite-tier
       magnitudes; stop when relative magnitude-error improvement < 0.5%
       (min 6 iters). ZY_GL_EARLYSTOP=0 disables (A/B + regression). */
    int early_stop = 1;
    double gl_tol = 0.01; /* measured: 0.01 costs +0.001 logspec vs 0.005 at 1.6x fewer iters (row82) */
    { const char *es = getenv("ZY_GL_EARLYSTOP"); if (es && es[0] == '0') early_stop = 0;
      const char *et = getenv("ZY_GL_TOL"); if (et) { double v = atof(et); if (v > 0) gl_tol = v; } }
    /* FGLA momentum (Perraudin et al.): extrapolate the signal-domain
       iterate y += beta*(y_new - y_prev) between projections, restart on
       error increase. ZY_GL_FAST=1 enables, ZY_GL_BETA sets momentum. */
    int gl_fast = 0; double gl_beta = 0.8;
    { const char *ef = getenv("ZY_GL_FAST"); if (ef && ef[0] == '1') gl_fast = 1;
      const char *eb = getenv("ZY_GL_BETA"); if (eb) { double v = atof(eb); if (v >= 0 && v < 1) gl_beta = v; } }
    /* coarse-to-fine GL (row98): first K iterations on the even-frame subset
       (half the ISTFT/STFT cost, fewer constraints per the hop-doubling
       literature), phase interpolated back to odd frames, then the normal
       full loop runs the remaining budget. ZY_GL_COARSE=K (0=off). */
    int gl_coarse = 0;
    { const char *ec = getenv("ZY_GL_COARSE"); if (ec) { int v = atoi(ec); if (v > 0) gl_coarse = v; } }
    if (gl_coarse > 0 && sp->frames >= 16 && iters > gl_coarse + 2) {
        int fc = (sp->frames + 1) / 2;
        Spec cs; memset(&cs, 0, sizeof cs);
        cs.bins = sp->bins; cs.frames = fc;
        cs.mag = (float *)xmalloc(sizeof(float) * (size_t)sp->bins * (size_t)fc);
        cs.sinp = (float *)xmalloc(sizeof(float) * (size_t)sp->bins * (size_t)fc);
        cs.cosp = (float *)xmalloc(sizeof(float) * (size_t)sp->bins * (size_t)fc);
        for (int b = 0; b < sp->bins; ++b)
            for (int k = 0; k < fc; ++k) {
                size_t so = (size_t)b * sp->frames + (size_t)(2 * k);
                size_t dof = (size_t)b * fc + (size_t)k;
                cs.mag[dof] = sp->mag[so]; cs.sinp[dof] = sp->sinp[so]; cs.cosp[dof] = sp->cosp[so];
            }
        int cok = 1;
        for (int it = 0; it < gl_coarse && cok; ++it) {
            if (use_map) { if (istft_run_map(&cs, n_fft, len, y)) cok = 0; }
            else if (istft_run(&cs, n_fft, hop * 2, cap, y)) cok = 0;
            if (!cok) break;
            Spec ns; memset(&ns, 0, sizeof ns);
            if (use_map) { if (stft_run_map(y, len, n_fft, fc, &ns)) cok = 0; }
            else if (stft_run(y, cap, n_fft, hop * 2, &ns)) cok = 0;
            if (!cok) break;
            int nf2 = ns.frames < fc ? ns.frames : fc;
            for (int i = 0; i < sp->bins * nf2; ++i) { cs.sinp[i] = ns.sinp[i]; cs.cosp[i] = ns.cosp[i]; }
            spec_free(&ns);
        }
        if (cok) {
            for (int b = 0; b < sp->bins; ++b)
                for (int f = 0; f < sp->frames; ++f) {
                    size_t o = (size_t)b * sp->frames + (size_t)f;
                    if ((f & 1) == 0) {
                        size_t co = (size_t)b * fc + (size_t)(f / 2);
                        sp->sinp[o] = cs.sinp[co]; sp->cosp[o] = cs.cosp[co];
                    } else {
                        int k = f / 2;
                        size_t c0 = (size_t)b * fc + (size_t)k;
                        size_t c1 = (size_t)b * fc + (size_t)(k + 1 < fc ? k + 1 : k);
                        float ss = cs.sinp[c0] + cs.sinp[c1], cc = cs.cosp[c0] + cs.cosp[c1];
                        float mm = sqrtf(ss * ss + cc * cc);
                        if (mm > 1e-9f) { sp->sinp[o] = ss / mm; sp->cosp[o] = cc / mm; }
                    }
                }
            iters -= gl_coarse;
        }
        spec_free(&cs);
    }
    float *yprev = NULL, *ynew = NULL;
    if (gl_fast) { yprev = (float *)xmalloc(sizeof(float) * cap); ynew = (float *)xmalloc(sizeof(float) * cap); if (!yprev || !ynew) gl_fast = 0; }
    int have_extrap = 0;
    double prev_err = 0;
    for (int it = 0; it < iters; ++it) {
        if (!have_extrap) {
            if (use_map) { if (istft_run_map(sp, n_fft, len, y)) break; }
            else if (istft_run(sp, n_fft, hop, cap, y)) break;
        }
        have_extrap = 0;
        Spec ns; memset(&ns, 0, sizeof ns);
        if (use_map) { if (stft_run_map(y, len, n_fft, sp->frames, &ns)) break; }
        else if (stft_run(y, cap, n_fft, hop, &ns)) break;
        int nf = ns.frames < sp->frames ? ns.frames : sp->frames;
        double err_num = 0, err_den = 0;
        for (int i = 0; i < sp->bins * nf; ++i) {
            /* project consistent phase onto the model magnitude (classic GL):
               direction from the re-analysed frame, magnitude stays model's */
            sp->sinp[i] = ns.sinp[i]; sp->cosp[i] = ns.cosp[i]; /* stored phasor is already unit: atan2+sin/cos round-trip is identity */
            err_num += fabs((double)ns.mag[i] - sp->mag[i]);
            err_den += sp->mag[i];
        }
        spec_free(&ns);
        double err = err_den > 0 ? err_num / err_den : 0;
        if (early_stop) {
            if (it >= 5 && prev_err > 0 && (prev_err - err) < prev_err * gl_tol) {
                const char *dbg = getenv("ZY_GL_DEBUG");
                if (dbg && dbg[0] == '1') fprintf(stderr, "gl_polish: stopped at iter %d/%d\n", it + 1, iters);
                break;
            }
        }
        if (gl_fast && it + 1 < iters) {
            if (use_map) { if (istft_run_map(sp, n_fft, len, ynew)) break; }
            else if (istft_run(sp, n_fft, hop, cap, ynew)) break;
            if (it == 0 || (prev_err > 0 && err > prev_err)) {
                /* first step or error grew: plain iterate (restart) */
                memcpy(y, ynew, sizeof(float) * cap);
            } else {
                for (size_t i2 = 0; i2 < cap; ++i2) y[i2] = (float)(ynew[i2] + gl_beta * (ynew[i2] - yprev[i2]));
            }
            float *swp = yprev; yprev = ynew; ynew = swp;
            have_extrap = 1;
        }
        prev_err = err;
    }
    free(yprev); free(ynew);
    free(y);
}

/* ---------------- band layout ---------------- */

typedef struct { const char *name; float crossover_after; } BandDef;

/* v2: 9 basins. Legacy: original 5. */
static const BandDef bands_v2[] = {
    {"SUB", 100.0f}, {"BASS", 300.0f}, {"LOWMID", 1000.0f}, {"MID", 2500.0f},
    {"PRESENCE", 5000.0f}, {"BRILLIANCE", 8000.0f}, {"AIRLO", 12000.0f},
    {"AIR", 16000.0f}, {"HARMONICS", 0.0f}
};
static const BandDef bands_legacy[] = {
    {"BASS", 300.0f}, {"MIDS", 4000.0f}, {"PRESENCE", 10000.0f},
    {"TREBLE", 16000.0f}, {"HARMONICS", 0.0f}
};

/* band row span [y0,y1) and bin span [b0,b1) for band k of nb */
static void band_span(const ZephyrParams *p, int nb_used, int zone_h, int bins,
                      int k, const BandDef *bands, int *y0, int *y1, int *b0, int *b1)
{
    float sr = (float)p->sample_rate;
    int bin_lo = 0;
    for (int j = 0; j <= k; ++j) {
        int bin_hi = (j == nb_used - 1 || bands[j].crossover_after <= 0.0f)
                         ? bins
                         : (int)floorf(bands[j].crossover_after * (float)p->n_fft / sr + 0.5f);
        if (bin_hi > bins) bin_hi = bins;
        if (bin_hi < bin_lo) bin_hi = bin_lo;
        int yy0, yy1;
        if (p->legacy) {
            /* original fixed bar heights over 10 bars: legacy bands occupy
               0-2, 2-5, 5-7, 7-8, 8-9 of the 10-bar grid */
            static const int lg[7] = {0, 2, 5, 7, 8, 9, 10};
            int zone = zone_h; /* bars measured over full height passed in */
            yy0 = lg[k] * zone / 10;
            yy1 = lg[k + 1] * zone / 10;
        } else {
            /* v2: mel-warped rows -- low basins get MORE rows than bins (peak-safe
               complex resize), highs fewer. Min 2 rows/band, last band fills zone. */
            float mel_max = 2595.0f * log10f(1.0f + 0.5f * sr / 700.0f);
            float flo = (float)bin_lo * sr / (float)p->n_fft;
            float fhi = (float)bin_hi * sr / (float)p->n_fft;
            yy0 = (int)((2595.0f * log10f(1.0f + flo / 700.0f)) / mel_max * (float)zone_h);
            yy1 = (int)((2595.0f * log10f(1.0f + fhi / 700.0f)) / mel_max * (float)zone_h);
            if (yy1 < yy0 + 2) yy1 = yy0 + 2;
            if (yy1 > zone_h) yy1 = zone_h;
            if (yy0 > zone_h - 1) yy0 = zone_h - 1;
            if (p->gate_mode & 8) { /* freq-flip: bass at BOTTOM (spectrogram convention) */
                int t0 = zone_h - yy1, t1 = zone_h - yy0;
                yy0 = t0; yy1 = t1;
            }
        }
        if (j == k) { *y0 = yy0; *y1 = yy1; *b0 = bin_lo; *b1 = bin_hi; }
        bin_lo = bin_hi;
    }
}

/* ---------------- chroma (decorative bar; simplified librosa-style) ---------------- */

static void chroma_fill(const Spec *sp, const ZephyrParams *p, float *chroma /*12 x frames*/)
{
    memset(chroma, 0, sizeof(float) * 12 * (size_t)sp->frames);
    for (int b = 1; b < sp->bins; ++b) {
        float f = (float)b * (float)p->sample_rate / (float)p->n_fft;
        if (f < 20.0f) continue;
        float midi = 69.0f + 12.0f * logf(f / 440.0f) / logf(2.0f);
        int pc = (int)floorf(midi + 0.5f) % 12;
        if (pc < 0) pc += 12;
        for (int t = 0; t < sp->frames; ++t)
            chroma[(size_t)pc * sp->frames + t] += sp->mag[(size_t)b * sp->frames + t];
    }
}

/* tiny HSV->RGB for the chroma/profile bars (visual variety, no data cost) */
static int zy_cmp_f(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return (x > y) - (x < y); }

static void hsv2rgb(float h, float s, float v, float *r, float *g, float *b)
{
    float c = v * s, x = c * (1.0f - fabsf(fmodf(h * 6.0f, 2.0f) - 1.0f)), m = v - c;
    float rr = 0, gg = 0, bb = 0;
    int sec = (int)floorf(h * 6.0f) % 6;
    if (sec == 0) { rr = c; gg = x; }
    else if (sec == 1) { rr = x; gg = c; }
    else if (sec == 2) { gg = c; bb = x; }
    else if (sec == 3) { gg = x; bb = c; }
    else if (sec == 4) { rr = x; bb = c; }
    else { rr = c; bb = x; }
    *r = rr + m; *g = gg + m; *b = bb + m;
}

/* plasma-like perceptual thermal ramp (6 anchors, RGB lerp). Perceptually
   ordered magnitude identity: dark purple -> magenta -> orange -> yellow. */
static const float ZY_PLASMA[6][3] = {
    {0.051f, 0.031f, 0.529f}, {0.494f, 0.012f, 0.659f}, {0.798f, 0.280f, 0.469f},
    {0.929f, 0.475f, 0.325f}, {0.988f, 0.761f, 0.353f}, {0.941f, 0.976f, 0.129f}};
static void plasma_rgb(float x, float *r, float *g, float *b)
{
    x = clampf(x, 0.0f, 1.0f) * 5.0f;
    int k = (int)x; if (k > 4) k = 4;
    float f = x - (float)k;
    *r = ZY_PLASMA[k][0] + (ZY_PLASMA[k + 1][0] - ZY_PLASMA[k][0]) * f;
    *g = ZY_PLASMA[k][1] + (ZY_PLASMA[k + 1][1] - ZY_PLASMA[k][1]) * f;
    *b = ZY_PLASMA[k][2] + (ZY_PLASMA[k + 1][2] - ZY_PLASMA[k][2]) * f;
}
/* Oklab-interpolated plasma: same 6 sRGB anchors, interpolation in
   Oklab (perceptually uniform; Ottosson 2020) instead of sRGB. Anchors
   below are the Oklab coordinates of ZY_PLASMA. */
static const float ZY_PLASMA_OKL[6][3] = {
    {0.2925f, -0.0083f, -0.1875f}, {0.4487f, 0.1518f, -0.1608f},
    {0.5939f, 0.1718f, 0.0041f}, {0.7019f, 0.1189f, 0.0956f},
    {0.8473f, 0.0246f, 0.1347f}, {0.9437f, -0.0778f, 0.1889f}};

static float zy_gamma_enc(float c)
{
    if (c <= 0.0f) return 0.0f;
    if (c <= 0.0031308f) return 12.92f * c;
    return 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
}

static void plasma_oklab_rgb(float x, float *r, float *g, float *b)
{
    x = clampf(x, 0.0f, 1.0f) * 5.0f;
    int k = (int)x; if (k > 4) k = 4;
    float f = x - (float)k;
    float L = ZY_PLASMA_OKL[k][0] + (ZY_PLASMA_OKL[k + 1][0] - ZY_PLASMA_OKL[k][0]) * f;
    float A = ZY_PLASMA_OKL[k][1] + (ZY_PLASMA_OKL[k + 1][1] - ZY_PLASMA_OKL[k][1]) * f;
    float B = ZY_PLASMA_OKL[k][2] + (ZY_PLASMA_OKL[k + 1][2] - ZY_PLASMA_OKL[k][2]) * f;
    float l = L + 0.3963377774f * A + 0.2158037573f * B;
    float m = L - 0.1055613458f * A - 0.0638541728f * B;
    float s = L - 0.0894841775f * A - 1.2914855480f * B;
    l = l * l * l; m = m * m * m; s = s * s * s;
    float lr = 4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s;
    float lg = -1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s;
    float lb = -0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s;
    *r = clampf(zy_gamma_enc(lr), 0.0f, 1.0f);
    *g = clampf(zy_gamma_enc(lg), 0.0f, 1.0f);
    *b = clampf(zy_gamma_enc(lb), 0.0f, 1.0f);
}

static float plasma_oklab_invert(float r, float g, float b)
{
    static float LUT[257][3];
    static int built = 0;
    if (!built) {
        for (int i = 0; i <= 256; ++i)
            plasma_oklab_rgb((float)i / 256.0f, &LUT[i][0], &LUT[i][1], &LUT[i][2]);
        built = 1;
    }
    int best_i = 0;
    float best_d = 1e30f;
    for (int i = 0; i <= 256; ++i) {
        float dr = LUT[i][0] - r, dg = LUT[i][1] - g, db = LUT[i][2] - b;
        float d = dr * dr + dg * dg + db * db;
        if (d < best_d) { best_d = d; best_i = i; }
    }
    return (float)best_i / 256.0f;
}

static float plasma_invert(float r, float g, float b)
{
    /* static LUT + coarse(step 8) to fine(+/-8) nearest search: ~30x fewer
       evals than the exhaustive 257-scan; curve is monotone enough that
       coarse-to-fine matches exhaustive (verified by wav md5 parity). */
    static float LUT[257][3];
    static int lut_built = 0;
    if (!lut_built) {
        for (int i = 0; i <= 256; ++i) plasma_rgb((float)i / 256.0f, &LUT[i][0], &LUT[i][1], &LUT[i][2]);
        lut_built = 1;
    }
    int bi = 0; float bd = 1e30f;
    for (int i = 0; i <= 256; i += 8) {
        float dr = r - LUT[i][0], dg = g - LUT[i][1], db = b - LUT[i][2];
        float d = dr * dr + dg * dg + db * db;
        if (d < bd) { bd = d; bi = i; }
    }
    int lo = bi - 8 < 0 ? 0 : bi - 8, hi = bi + 8 > 256 ? 256 : bi + 8;
    for (int i = lo; i <= hi; ++i) {
        float dr = r - LUT[i][0], dg = g - LUT[i][1], db = b - LUT[i][2];
        float d = dr * dr + dg * dg + db * db;
        if (d < bd) { bd = d; bi = i; }
    }
    return (float)bi / 256.0f;
}

/* cividis (Nunez et al. 2018): CVD-safe blue->yellow ramp, anchors sampled
   from the published 256-entry table every 1/16, piecewise linear. */
static const float CIV[17][3] = {
    {0.0f, 0.1351f, 0.3048f},
    {0.0f, 0.1761f, 0.4076f},
    {0.0956f, 0.2176f, 0.4366f},
    {0.1903f, 0.2616f, 0.4263f},
    {0.2597f, 0.3051f, 0.4228f},
    {0.3206f, 0.3486f, 0.4259f},
    {0.3774f, 0.3924f, 0.4349f},
    {0.4318f, 0.437f, 0.45f},
    {0.4851f, 0.4825f, 0.4704f},
    {0.5441f, 0.5289f, 0.4719f},
    {0.6052f, 0.5768f, 0.4644f},
    {0.668f, 0.6262f, 0.4493f},
    {0.7324f, 0.6774f, 0.4257f},
    {0.7985f, 0.7306f, 0.3926f},
    {0.8664f, 0.786f, 0.3466f},
    {0.9367f, 0.8438f, 0.2809f},
    {0.9957f, 0.9093f, 0.2178f},
};

static void cividis_rgb(float x, float *r, float *g, float *b)
{
    if (x <= 0.0f) { *r = CIV[0][0]; *g = CIV[0][1]; *b = CIV[0][2]; return; }
    if (x >= 1.0f) { *r = CIV[16][0]; *g = CIV[16][1]; *b = CIV[16][2]; return; }
    float fx = x * 16.0f;
    int seg = (int)fx;
    float fr = fx - (float)seg;
    *r = CIV[seg][0] + (CIV[seg + 1][0] - CIV[seg][0]) * fr;
    *g = CIV[seg][1] + (CIV[seg + 1][1] - CIV[seg][1]) * fr;
    *b = CIV[seg][2] + (CIV[seg + 1][2] - CIV[seg][2]) * fr;
}

/* viridis ramp (row149): canonical d3-scale-chromatic 256-entry table
   anchors every 1/16 (440154..fde725), re-interpolated piecewise-linear. */
static const float ZY_VIRIDIS[17][3] = {
    {0.2667f, 0.0039f, 0.3294f}, {0.2824f, 0.0941f, 0.4157f},
    {0.2784f, 0.1765f, 0.4824f}, {0.2588f, 0.2510f, 0.5255f},
    {0.2314f, 0.3216f, 0.5451f}, {0.2000f, 0.3882f, 0.5529f},
    {0.1725f, 0.4471f, 0.5569f}, {0.1490f, 0.5098f, 0.5569f},
    {0.1294f, 0.5686f, 0.5490f}, {0.1216f, 0.6235f, 0.5333f},
    {0.1529f, 0.6784f, 0.5059f}, {0.2392f, 0.7373f, 0.4549f},
    {0.3608f, 0.7843f, 0.3882f}, {0.5059f, 0.8275f, 0.3020f},
    {0.6667f, 0.8627f, 0.1961f}, {0.8353f, 0.8863f, 0.1020f},
    {0.9922f, 0.9059f, 0.1451f},
};
static void viridis_rgb(float x, float *r, float *g, float *b)
{
    x = clampf(x, 0.0f, 1.0f) * 16.0f;
    int i = (int)x; if (i > 15) i = 15;
    float f = x - (float)i;
    *r = ZY_VIRIDIS[i][0] + (ZY_VIRIDIS[i + 1][0] - ZY_VIRIDIS[i][0]) * f;
    *g = ZY_VIRIDIS[i][1] + (ZY_VIRIDIS[i + 1][1] - ZY_VIRIDIS[i][1]) * f;
    *b = ZY_VIRIDIS[i][2] + (ZY_VIRIDIS[i + 1][2] - ZY_VIRIDIS[i][2]) * f;
}
static float viridis_invert(float r, float g, float b)
{
    static float LUT[257][3];
    static int built = 0;
    if (!built) {
        for (int i = 0; i <= 256; ++i)
            viridis_rgb((float)i / 256.0f, &LUT[i][0], &LUT[i][1], &LUT[i][2]);
        built = 1;
    }
    int best_i = 0;
    float best_d = 1e30f;
    for (int i = 0; i <= 256; ++i) {
        float dr = LUT[i][0] - r, dg = LUT[i][1] - g, db = LUT[i][2] - b;
        float d = dr * dr + dg * dg + db * db;
        if (d < best_d) { best_d = d; best_i = i; }
    }
    int lo = best_i - 8 < 0 ? 0 : best_i - 8;
    int hi = best_i + 8 > 256 ? 256 : best_i + 8;
    for (int i = lo; i <= hi; ++i) {
        float dr = LUT[i][0] - r, dg = LUT[i][1] - g, db = LUT[i][2] - b;
        float d = dr * dr + dg * dg + db * db;
        if (d < best_d) { best_d = d; best_i = i; }
    }
    return (float)best_i / 256.0f;
}
/* row150: generic 17-anchor ramp (magma/inferno) sharing cividis_shape */
static void zy_ramp17_rgb(const float T[17][3], float x, float *r, float *g, float *b)
{
    x = clampf(x, 0.0f, 1.0f) * 16.0f;
    int i = (int)x; if (i > 15) i = 15;
    float f = x - (float)i;
    *r = T[i][0] + (T[i + 1][0] - T[i][0]) * f;
    *g = T[i][1] + (T[i + 1][1] - T[i][1]) * f;
    *b = T[i][2] + (T[i + 1][2] - T[i][2]) * f;
}
typedef void (*zy_ramp_fn)(float, float *, float *, float *);
static float zy_ramp_invert(zy_ramp_fn fn, float r, float g, float b)
{
    static float LUT[8][257][3];
    static int lut_which[8];
    static zy_ramp_fn lut_fn[8];
    int slot = -1;
    for (int k = 0; k < 8; ++k) if (lut_fn[k] == fn) { slot = k; break; }
    if (slot < 0) {
        slot = 0;
        for (int k = 0; k < 8; ++k) if (!lut_which[k]) { slot = k; break; }
        lut_fn[slot] = fn; lut_which[slot] = 1;
        for (int i = 0; i <= 256; ++i) fn((float)i / 256.0f, &LUT[slot][i][0], &LUT[slot][i][1], &LUT[slot][i][2]);
    }
    int best_i = 0; float best_d = 1e30f;
    for (int i = 0; i <= 256; ++i) {
        float dr = LUT[slot][i][0] - r, dg = LUT[slot][i][1] - g, db = LUT[slot][i][2] - b;
        float d = dr * dr + dg * dg + db * db;
        if (d < best_d) { best_d = d; best_i = i; }
    }
    int lo = best_i - 8 < 0 ? 0 : best_i - 8;
    int hi = best_i + 8 > 256 ? 256 : best_i + 8;
    for (int i = lo; i <= hi; ++i) {
        float dr = LUT[slot][i][0] - r, dg = LUT[slot][i][1] - g, db = LUT[slot][i][2] - b;
        float d = dr * dr + dg * dg + db * db;
        if (d < best_d) { best_d = d; best_i = i; }
    }
    return (float)best_i / 256.0f;
}
static const float ZY_MAGMA[17][3] = {
    {0.0000f, 0.0000f, 0.0157f}, {0.0392f, 0.0314f, 0.1333f},
    {0.1137f, 0.0667f, 0.2784f}, {0.2118f, 0.0627f, 0.4196f},
    {0.3176f, 0.0706f, 0.4863f}, {0.4157f, 0.1098f, 0.5059f},
    {0.5137f, 0.1490f, 0.5059f}, {0.6118f, 0.1804f, 0.4980f},
    {0.7176f, 0.2157f, 0.4745f}, {0.8118f, 0.2510f, 0.4392f},
    {0.8980f, 0.3137f, 0.3922f}, {0.9569f, 0.4118f, 0.3608f},
    {0.9843f, 0.5294f, 0.3804f}, {0.9961f, 0.6471f, 0.4431f},
    {0.9961f, 0.7608f, 0.5294f}, {0.9922f, 0.8784f, 0.6314f},
    {0.9882f, 0.9922f, 0.7490f},
};
static const float ZY_INFERNO[17][3] = {
    {0.0000f, 0.0000f, 0.0157f}, {0.0431f, 0.0275f, 0.1412f},
    {0.1294f, 0.0471f, 0.2902f}, {0.2392f, 0.0353f, 0.3961f},
    {0.3412f, 0.0627f, 0.4314f}, {0.4431f, 0.0980f, 0.4314f},
    {0.5412f, 0.1333f, 0.4157f}, {0.6392f, 0.1725f, 0.3804f},
    {0.7373f, 0.2157f, 0.3294f}, {0.8157f, 0.2706f, 0.2706f},
    {0.8902f, 0.3490f, 0.2000f}, {0.9451f, 0.4431f, 0.1216f},
    {0.9765f, 0.5490f, 0.0392f}, {0.9882f, 0.6667f, 0.0588f},
    {0.9765f, 0.7882f, 0.1961f}, {0.9490f, 0.9098f, 0.3961f},
    {0.9882f, 1.0000f, 0.6431f},
};
/* row151: turbo ramp (Google polynomial coefficients via d3-scale-chromatic
   source, fetched online) sampled to 17 anchors. */
static const float ZY_TURBO[17][3] = {
    {0.1357f, 0.0914f, 0.1067f},
    {0.2874f, 0.2434f, 0.6842f},
    {0.2691f, 0.4134f, 0.9338f},
    {0.1978f, 0.5836f, 0.9704f},
    {0.1487f, 0.7382f, 0.8827f},
    {0.1614f, 0.8643f, 0.7363f},
    {0.2475f, 0.9513f, 0.5765f},
    {0.3965f, 0.9921f, 0.4318f},
    {0.5825f, 0.9830f, 0.3162f},
    {0.7712f, 0.9239f, 0.2334f},
    {0.9266f, 0.8189f, 0.1787f},
    {1.0000f, 0.6765f, 0.1430f},
    {1.0000f, 0.5099f, 0.1153f},
    {0.9411f, 0.3373f, 0.0858f},
    {0.7953f, 0.1824f, 0.0495f},
    {0.6393f, 0.0743f, 0.0085f},
    {0.5649f, 0.0484f, 0.0000f},
};
static void turbo_rgb(float x, float *r, float *g, float *b) { zy_ramp17_rgb(ZY_TURBO, x, r, g, b); }
static void magma_rgb(float x, float *r, float *g, float *b) { zy_ramp17_rgb(ZY_MAGMA, x, r, g, b); }
static void inferno_rgb(float x, float *r, float *g, float *b) { zy_ramp17_rgb(ZY_INFERNO, x, r, g, b); }
/* row193: canonical plasma (d3 viridis.js table, row150 fetch) + cubehelix
   default (Green; d3 interpolateCubehelixLong 300->-240 long arc) */
static const float ZY_PLASMA_CANON[17][3] = {
    {0.0510f, 0.0314f, 0.5294f}, {0.1922f, 0.0196f, 0.5922f},
    {0.2980f, 0.0078f, 0.6314f}, {0.4000f, 0.0000f, 0.6549f},
    {0.4941f, 0.0118f, 0.6588f}, {0.5843f, 0.0667f, 0.6314f},
    {0.6667f, 0.1373f, 0.5843f}, {0.7373f, 0.2078f, 0.5294f},
    {0.8000f, 0.2784f, 0.4706f}, {0.8510f, 0.3451f, 0.4157f},
    {0.8980f, 0.4196f, 0.3647f}, {0.9412f, 0.4980f, 0.3098f},
    {0.9725f, 0.5804f, 0.2549f}, {0.9922f, 0.6706f, 0.2000f},
    {0.9922f, 0.7647f, 0.1569f}, {0.9765f, 0.8667f, 0.1451f},
    {0.9412f, 0.9765f, 0.1294f},
};
static const float ZY_CUBEHELIX[17][3] = {
    {0.0000f, 0.0000f, 0.0000f}, {0.0116f, 0.0849f, 0.0811f},
    {0.0273f, 0.1721f, 0.1391f}, {0.0527f, 0.2579f, 0.1777f},
    {0.0922f, 0.3392f, 0.2021f}, {0.1478f, 0.4137f, 0.2188f},
    {0.2199f, 0.4801f, 0.2343f}, {0.3066f, 0.5381f, 0.2550f},
    {0.4047f, 0.5883f, 0.2864f}, {0.5093f, 0.6324f, 0.3326f},
    {0.6150f, 0.6728f, 0.3958f}, {0.7160f, 0.7125f, 0.4760f},
    {0.8067f, 0.7545f, 0.5713f}, {0.8827f, 0.8019f, 0.6777f},
    {0.9408f, 0.8575f, 0.7894f}, {0.9796f, 0.9232f, 0.8994f},
    {1.0000f, 1.0000f, 1.0000f},
};
static void plasma_canon_rgb(float x, float *r, float *g, float *b) { zy_ramp17_rgb(ZY_PLASMA_CANON, x, r, g, b); }
static void cubehelix_rgb(float x, float *r, float *g, float *b) { zy_ramp17_rgb(ZY_CUBEHELIX, x, r, g, b); }

static float cividis_invert(float r, float g, float b)
{
    static float LUT[257][3];
    static int built = 0;
    if (!built) {
        for (int i = 0; i <= 256; ++i)
            cividis_rgb((float)i / 256.0f, &LUT[i][0], &LUT[i][1], &LUT[i][2]);
        built = 1;
    }
    int best_i = 0;
    float best_d = 1e30f;
    for (int i = 0; i <= 256; ++i) {
        float dr = LUT[i][0] - r, dg = LUT[i][1] - g, db = LUT[i][2] - b;
        float d = dr * dr + dg * dg + db * db;
        if (d < best_d) { best_d = d; best_i = i; }
    }
    int lo = best_i - 8 < 0 ? 0 : best_i - 8;
    int hi = best_i + 8 > 256 ? 256 : best_i + 8;
    for (int i = lo; i <= hi; ++i) {
        float dr = LUT[i][0] - r, dg = LUT[i][1] - g, db = LUT[i][2] - b;
        float d = dr * dr + dg * dg + db * db;
        if (d < best_d) { best_d = d; best_i = i; }
    }
    return (float)best_i / 256.0f;
}

/* v2 header strip: self-describing params. 16px blocks across the top.
 * byte values: [0]='Z' [1]='H' [2]=version [3]=res/16 lo [4]=res/16 hi
 * [5]=sr/1000 [6]=n_fft/256 [7]=duration [8]=bands [9]=flags(legacy|gl<<4) */
/* header block width: 16px at res>=512 (legacy layout, byte-identical);
   compact 8px below (basin blocks fit x<160, misc at block 20) */
static int zy_hdr_bw(int res) { return res >= 512 ? 16 : (res >= 256 ? 8 : 4); }
static int zy_hdr_misc_blk(int res) { return res >= 512 ? 30 : 20; }
static int zy_hdr_misc2_blk(int res) { return res >= 512 ? 29 : 21; } /* row150: ramp flags (viridis/magma/inferno); vals[9] is a byte at depth8 so bits>=256 truncated (measured blk9=8) */

/* v4 header: vals[5] is an index into this standard-rate table (the v2/v3
   sr/1000 rule truncated 44100 -> 44000: every non-48k decode played at the
   wrong speed, measured in the row89 audit). Index 255 = legacy /1000. */
static const int zy_sr_table[16] = {8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000, 88200, 96000, 176400, 192000, 0, 0, 0};
int zephyr_sr_index(int sr) { for (int i = 0; zy_sr_table[i]; ++i) if (zy_sr_table[i] == sr) return i; return -1; }
static int zy_sr_from_index(int idx) { return (idx >= 0 && idx < 16 && zy_sr_table[idx]) ? zy_sr_table[idx] : idx * 1000; }

static void header_write(uint16_t *rgb, int w, int nch, float maxv, const ZephyrParams *p, int nbands,
                         const float *basin_peaks_db)
{
    int v3 = (p->depth == 16 || p->channels >= 4 || p->pred || p->alpha_mode || p->gate_mode);
    int sri = zephyr_sr_index(p->sample_rate);
    int v4 = sri >= 0; /* standard rate: exact sr via index (v4 layout == v3 + vals[5] index) */
    int basin = (p->gate_mode & 4) && basin_peaks_db;
    int nb2 = v3 ? (basin ? 11 + nbands : 11) : 10;
    uint16_t vals[27];
    float sc = maxv / 255.0f;
    vals[0] = (uint16_t)('Z' * sc + 0.5f); vals[1] = (uint16_t)('H' * sc + 0.5f);
    vals[2] = (uint16_t)((v4 ? 4 : (v3 ? 3 : 2)) * sc + 0.5f);
    vals[3] = (uint16_t)(((p->res / 16) & 0xFF) * sc + 0.5f);
    vals[4] = (uint16_t)((((p->res / 16) >> 8) & 0xFF) * sc + 0.5f);
    vals[5] = (uint16_t)(((v4 ? sri : p->sample_rate / 1000)) * sc + 0.5f);
    vals[6] = (uint16_t)((p->n_fft / 256) * sc + 0.5f);
    vals[7] = (uint16_t)(p->duration_secs * sc + 0.5f);
    vals[8] = (uint16_t)(nbands * sc + 0.5f);
    vals[9] = (uint16_t)(((p->legacy ? 1 : 0) | ((p->gate_mode & 16) ? 2 : 0) | ((p->gate_mode & 32) ? 8 : 0) | ((p->gate_mode & 64) ? 4 : 0) | ((p->gl_iters > 15 ? 15 : p->gl_iters) << 4)) * sc + 0.5f); /* row150: ramp bits moved to misc2 block (byte overflow) */
    vals[10] = (uint16_t)(((p->depth == 16 ? 1 : 0) | (p->pred ? 2 : 0) |
                           ((p->alpha_mode & 1) ? 4 : 0) | (p->channels >= 4 ? 8 : 0) |
                           ((p->gate_mode & 1) ? 16 : 0) | ((p->gate_mode & 2) ? 32 : 0) |
                           ((p->gate_mode & 4) ? 64 : 0) | ((p->gate_mode & 8) ? 128 : 0)) * sc + 0.5f);
    if (basin)
        for (int k = 0; k < nbands; ++k) {
            float pk = clampf((basin_peaks_db[k] + 140.0f) / 140.0f, 0.0f, 1.0f);
            vals[11 + k] = (uint16_t)(pk * 255.0f * sc + 0.5f);
        }
    int hbw = zy_hdr_bw(w);
    for (int blk = 0; blk < nb2; ++blk)
        for (int yy = 0; yy < ZY_HEADER_H; ++yy)
            for (int xx = 0; xx < hbw; ++xx) {
                uint16_t *px = rgb + ((size_t)yy * w + blk * hbw + xx) * (size_t)nch;
                px[0] = vals[blk]; px[1] = vals[blk]; px[2] = vals[blk];
            }
    /* misc flags block 30 (res >= 512 only; block 31 collides with the right
       sidebar at res 512): value 255 if blockchroma (gate 128) else 0.
       Written unconditionally so decode never reads stale pixels. */
    if (w >= 128) {
        int mblk = zy_hdr_misc_blk(w) * hbw;
        for (int yy = 0; yy < ZY_HEADER_H; ++yy)
            for (int xx = 0; xx < hbw; ++xx) {
                uint16_t *px = rgb + ((size_t)yy * w + mblk + xx) * (size_t)nch;
                int miscv = ((p->gate_mode & 128) ? 128 : 0) | ((p->gate_mode & 256) ? 64 : 0) | ((p->gate_mode & 512) ? 32 : 0) | ((p->gate_mode & 2048) ? 16 : 0) | ((p->gate_mode & 8192) ? 8 : 0) | ((p->gate_mode & 4096) ? 2 : 0) | ((p->gate_mode & 1024) ? 5 : 0); /* bit4=cividis bit1=hilbert-fold; low nibble: basin window code (5=50dB) */
                uint16_t mv = (uint16_t)(miscv * sc + 0.5f);
                px[0] = px[1] = px[2] = mv;
            }
        int m2blk = zy_hdr_misc2_blk(w) * hbw;
        for (int yy = 0; yy < ZY_HEADER_H; ++yy)
            for (int xx = 0; xx < hbw; ++xx) {
                uint16_t *px = rgb + ((size_t)yy * w + m2blk + xx) * (size_t)nch;
                int miscv2 = ((p->gate_mode & 16384) ? 1 : 0) | ((p->gate_mode & 32768) ? 2 : 0) | ((p->gate_mode & 65536) ? 4 : 0) | ((p->gate_mode & 131072) ? 8 : 0) | ((p->gate_mode & 262144) ? 16 : 0) | ((p->gate_mode & 524288) ? 32 : 0); /* row193: +cubehelix/plasma-canon */
                uint16_t mv2 = (uint16_t)(miscv2 * sc + 0.5f);
                px[0] = px[1] = px[2] = mv2;
            }
    }
}

/* reads header; returns 1 if v2/v3 magic found and params filled (res-dependent
 * fields overwritten), 0 otherwise (caller keeps its params = legacy path) */
static int header_read(const uint16_t *rgb, int w, int nch, float maxv, ZephyrParams *p)
{
    float sc = maxv / 255.0f;
    uint16_t vals[11]; memset(vals, 0, sizeof vals);
    int hbw = zy_hdr_bw(w);
    for (int blk = 0; blk < 3; ++blk) {
        float sum = 0.0f;
        for (int yy = 0; yy < ZY_HEADER_H; ++yy)
            for (int xx = 0; xx < hbw; ++xx)
                sum += (float)rgb[((size_t)yy * w + blk * hbw + xx) * (size_t)nch];
        vals[blk] = (uint16_t)(sum / (ZY_HEADER_H * hbw) / sc + 0.5f);
    }
    if (vals[0] != 'Z' || vals[1] != 'H' || (vals[2] != 2 && vals[2] != 3 && vals[2] != 4)) return 0;
    int misc31 = 0, misc32 = 0;
    if (w >= 128) {
        float sum = 0.0f;
        int mblk = zy_hdr_misc_blk(w) * hbw;
        for (int yy = 0; yy < ZY_HEADER_H; ++yy)
            for (int xx = 0; xx < hbw; ++xx)
                sum += (float)rgb[((size_t)yy * w + mblk + xx) * (size_t)nch];
        misc31 = (int)(sum / (ZY_HEADER_H * hbw) / sc + 0.5f); /* bit7=bc128 bit6=yc256 bit5=blk8-512 */
        float sum2 = 0.0f;
        int m2blk = zy_hdr_misc2_blk(w) * hbw;
        for (int yy = 0; yy < ZY_HEADER_H; ++yy)
            for (int xx = 0; xx < hbw; ++xx)
                sum2 += (float)rgb[((size_t)yy * w + m2blk + xx) * (size_t)nch];
        misc32 = (int)(sum2 / (ZY_HEADER_H * hbw) / sc + 0.5f); /* row150: bit0=viridis bit1=magma bit2=inferno */
    }
    int nb2 = (vals[2] >= 3) ? 11 : 10;
    for (int blk = 3; blk < nb2; ++blk) {
        float sum = 0.0f;
        for (int yy = 0; yy < ZY_HEADER_H; ++yy)
            for (int xx = 0; xx < hbw; ++xx)
                sum += (float)rgb[((size_t)yy * w + blk * hbw + xx) * (size_t)nch];
        vals[blk] = (uint16_t)(sum / (ZY_HEADER_H * hbw) / sc + 0.5f);
    }
    p->res = ((int)vals[3] | ((int)vals[4] << 8)) * 16;
    p->sample_rate = (vals[2] == 4) ? zy_sr_from_index(vals[5]) : vals[5] * 1000;
    p->n_fft = vals[6] * 256;
    p->duration_secs = vals[7];
    p->legacy = vals[9] & 1;
    p->gl_iters = (vals[9] >> 4) & 0xF;
    if (vals[2] >= 3) {
        int f2 = vals[10];
        p->depth = (f2 & 1) ? 16 : 8;
        p->pred = (f2 & 2) ? 1 : 0;
        p->alpha_mode = (f2 & 4) ? 1 : 0;
        p->channels = (f2 & 8) ? 4 : 3;
        p->gate_mode = ((f2 & 16) ? 1 : 0) | ((f2 & 32) ? 2 : 0) | ((f2 & 64) ? 4 : 0) | ((f2 & 128) ? 8 : 0) | ((vals[9] & 2) ? 16 : 0) | ((vals[9] & 8) ? 32 : 0) | ((vals[9] & 4) ? 64 : 0) | ((misc31 & 128) ? 128 : 0) | ((misc31 & 64) ? 256 : 0) | ((misc31 & 32) ? 512 : 0) | ((misc31 & 4) ? 1024 : 0) | ((misc31 & 16) ? 2048 : 0) | ((misc31 & 2) ? 4096 : 0) | ((misc31 & 8) ? 8192 : 0) | ((misc32 & 1) ? 16384 : 0) | ((misc32 & 2) ? 32768 : 0) | ((misc32 & 4) ? 65536 : 0) | ((misc32 & 8) ? 131072 : 0) | ((misc32 & 16) ? 262144 : 0) | ((misc32 & 32) ? 524288 : 0);
    }
    return 1;
}

const ZyResRung zy_res_ladder[] = {
    /* dur_secs = COLA/2 cap floor((res-32)*n_fft/2/48000) at 48kHz (row185:
       was pre-COLA-guard values sitting in the warn zone for res<512;
       field is informational -- caps are computed, not read) */
    {128, 1024, 1}, {192, 1024, 1}, {256, 1024, 2}, {320, 1024, 3},
    {384, 1024, 3}, {512, 1024, 5}, {640, 1024, 6}, {768, 1024, 7},
    {1024, 1024, 10}, {1536, 1024, 16}, {2048, 1024, 21}, {3072, 1024, 32},
    {4096, 1024, 43}, {6144, 1024, 65}, {8192, 1024, 87},
};
const int zy_res_ladder_n = (int)(sizeof(zy_res_ladder) / sizeof(zy_res_ladder[0]));
int zephyr_ladder_fft(int res)
{
    /* nearest rung by |res-rung| (log-distance: rungs grow ~1.5x) */
    double lr = log((double)(res > 0 ? res : 1024));
    int best = 1024; double bd = 1e30;
    for (int i = 0; i < zy_res_ladder_n; ++i) {
        double d = fabs(log((double)zy_res_ladder[i].res) - lr);
        if (d < bd) { bd = d; best = zy_res_ladder[i].n_fft; }
    }
    return best;
}

void zephyr_default_params(ZephyrParams *p)
{
    p->sample_rate = 48000;
    p->duration_secs = 4;
    p->res = 1024;
    p->n_fft = 1024; /* ladder-matched (row126; was fixed 2048) */
    p->legacy = 0;
    p->gl_iters = 0;
    p->depth = 8;
    p->channels = 3;
    p->pred = 0;
    p->alpha_mode = 0;
    p->gate_mode = 0;
}

/* ---------------- encode ---------------- */

static int encode_core(const ZephyrParams *p_in, const float *samples, size_t n, uint16_t *rgb_out)
{
    ZephyrParams p = *p_in;
    if (p.legacy) { p.depth = 8; p.channels = 3; p.pred = 0; p.alpha_mode = 0; p.gate_mode = 0; }
    if (p.depth != 16) p.depth = 8;
    if ((p.gate_mode & (32 | 2048 | 8192 | 16384 | 32768 | 65536 | 131072 | 262144 | 524288)) && p.channels < 4) p.channels = 4;
    if (p.pred) fprintf(stderr, "zephyr: warning: --pred is waveform-broken with the resize round trip (measured SNR -2dB vs phasor +13..21dB; logspec-only benefit). See CATALOG row154.\n");
    /* row126: FFT must be power-of-two >= 256 (header stores n_fft/256;
       radix-2 table needs pow2). Silent rc=-1 measured for --fft 768 --
       fail loud instead. */
    if (!p.legacy && (p.n_fft < 256 || (p.n_fft & (p.n_fft - 1)) != 0)) {
        fprintf(stderr, "zephyr: n_fft %d unsupported (need power of two >= 256; ladder default %d for res %d)\n",
                p.n_fft, zephyr_ladder_fft(p.res), p.res);
        return -1;
    }
    int nch = (p.channels >= 4) ? 4 : 3;
    float maxv = (p.depth == 16) ? 65535.0f : 255.0f;
    const BandDef *bands = p.legacy ? bands_legacy : bands_v2;
    int nb = p.legacy ? 5 : 9;
    size_t target = (size_t)p.sample_rate * (size_t)p.duration_secs;
    float *y = (float *)calloc(target, sizeof(float));
    if (!y) return -1;
    float peak = 0.0f;
    for (size_t i = 0; i < n && i < target; ++i) {
        y[i] = samples[i];
        float a = fabsf(samples[i]);
        if (a > peak) peak = a;
    }
    if (peak <= 0.0f) peak = 1.0f;

    int feat_w = p.res - 2 * ZY_SIDE_W;
    int hop = (int)(target / (size_t)(feat_w > 0 ? feat_w : 1));
    if (hop < 1) hop = 1;
    /* row152: COLA guard. Hann overlap-add needs hop <= n_fft/2 for clean
       reconstruction; hop > n_fft leaves overlap-add holes (measured:
       res512 dur10s hop1000 ls 2.405 rms 0.018; res2048 dur48 hop1142>1024
       dead). Fail loud in the garbage zone instead of emitting a silent tile. */
    if (!p.legacy) {
        if (hop > p.n_fft) {
            fprintf(stderr, "zephyr: duration too long for one tile: hop %d > n_fft %d (res %d, dur %ds); use gaad-shapes/poster to split, or a larger --res\n", hop, p.n_fft, p.res, p.duration_secs);
            free(y); return -1;
        }
        if (hop > p.n_fft / 2)
            fprintf(stderr, "zephyr: warning: hop %d > n_fft/2 %d (COLA degraded zone); fidelity will drop -- larger --res or poster split advised\n", hop, p.n_fft / 2);
    }
    Spec sp; memset(&sp, 0, sizeof sp);
    int stft_rc = p.legacy ? stft_run(y, target, p.n_fft, hop, &sp)
                           : stft_run_map(y, target, p.n_fft, feat_w, &sp);
    if (stft_rc) { free(y); return -1; }
    int bins = sp.bins, frames = sp.frames;

    /* global mag reference for dB (was librosa ref=max over the STFT) */
    float gmax = 0.0f;
    for (int i = 0; i < bins * frames; ++i) if (sp.mag[i] > gmax) gmax = sp.mag[i];
    if (gmax <= 0.0f) gmax = 1.0f;

    int header_h = p.legacy ? 0 : ZY_HEADER_H;
    int chroma_h = p.res / ZY_BARS;              /* bottom bar (legacy: 1 of 10 bars) */
    int zone_y0 = header_h;
    int zone_h = p.res - header_h - chroma_h;
    /* legacy zone measured over full res: emulate by zone over [0, res-chroma) */
    int legacy_zone_h = (p.res / ZY_BARS) * ZY_BARS; /* legacy: 10 bars over full height (Python-exact) */

    memset(rgb_out, 0, (size_t)p.res * p.res * (size_t)nch * sizeof(uint16_t));
    if (nch == 4) { uint16_t av = (uint16_t)maxv; for (size_t i = 3; i < (size_t)p.res * p.res * 4; i += 4) rgb_out[i] = av; }

    /* band data planes (mag dB norm, sin, cos) */
    float *plane = (float *)xmalloc(sizeof(float) * (size_t)feat_w * (size_t)(zone_h > 0 ? zone_h : 1));
    float *band_in = (float *)xmalloc(sizeof(float) * (size_t)bins * (size_t)frames);
    if (!plane || !band_in) { free(y); free(plane); free(band_in); spec_free(&sp); return -1; }

    float basin_peak_db[16];
    for (int k = 0; k < 16; ++k) basin_peak_db[k] = -140.0f;
    if (p.gate_mode & 1024) p.gate_mode |= 4; /* readability pack implies basin-norm */
    if (p.gate_mode & 2048) p.gate_mode |= 32; /* cividis implies thermal RGBA */
    if (p.gate_mode & 8192) p.gate_mode |= 32; /* oklab-plasma implies thermal RGBA */
    if (p.gate_mode & 16384) p.gate_mode |= 32; /* viridis implies thermal RGBA */
    if (p.gate_mode & 32768) p.gate_mode |= 32; /* magma implies thermal RGBA */
    if (p.gate_mode & 65536) p.gate_mode |= 32; /* inferno implies thermal RGBA */
    if (p.gate_mode & 131072) p.gate_mode |= 32; /* turbo implies thermal RGBA */
    if (p.gate_mode & 262144) p.gate_mode |= 32; /* row193 cubehelix implies thermal RGBA */
    if (p.gate_mode & 524288) p.gate_mode |= 32; /* row193 plasma-canon implies thermal RGBA */
    float basin_win = (p.gate_mode & 1024) ? 50.0f : 100.0f;
    for (int k = 0; k < nb; ++k) {
        int y0, y1, b0, b1;
        if (p.legacy) {
            int dummy_y0, dummy_y1;
            band_span(&p, nb, legacy_zone_h, bins, k, bands, &dummy_y0, &dummy_y1, &b0, &b1);
            y0 = dummy_y0; y1 = dummy_y1; /* Python-exact rows (zone_y0==0 in legacy) */
        } else {
            band_span(&p, nb, zone_h, bins, k, bands, &y0, &y1, &b0, &b1);
            y0 += zone_y0; y1 += zone_y0;
        }
        int bh = y1 - y0, bw = b1 - b0;
        if (bh <= 0 || bw <= 0) continue;
        /* three source planes resized into the band rows */
        float *srcs[3];
        float *mg = (float *)xmalloc(sizeof(float) * (size_t)bw * (size_t)frames);
        float *sn = (float *)xmalloc(sizeof(float) * (size_t)bw * (size_t)frames);
        float *cs = (float *)xmalloc(sizeof(float) * (size_t)bw * (size_t)frames);
        float *dst = (float *)xmalloc(sizeof(float) * (size_t)bh * (size_t)feat_w);
        if (!mg || !sn || !cs || !dst) {
            free(mg); free(sn); free(cs); free(dst);
            free(y); free(plane); free(band_in); spec_free(&sp); return -1;
        }
        if (p.legacy) {
            float db_cap = -ZY_LEGACY_TOPDB;
            for (int b = 0; b < bw; ++b)
                for (int tt = 0; tt < frames; ++tt) {
                    size_t o = (size_t)(b0 + b) * frames + tt;
                    float db = 20.0f * log10f(fmaxf(sp.mag[o], 1e-12f) / gmax);
                    if (db < db_cap) db = db_cap;      /* original: top_db=80 clamp */
                    if (db < -ZY_DB_RANGE) db = -ZY_DB_RANGE;
                    mg[(size_t)b * frames + tt] = (db + ZY_DB_RANGE) / ZY_DB_RANGE;
                    sn[(size_t)b * frames + tt] = sp.sinp[o] * 0.5f + 0.5f;
                    cs[(size_t)b * frames + tt] = sp.cosp[o] * 0.5f + 0.5f;
                }
            srcs[0] = mg; srcs[1] = sn; srcs[2] = cs;
            for (int c = 0; c < 3; ++c) {
                resize2d(srcs[c], bw, frames, dst, bh, feat_w);
                for (int r = 0; r < bh; ++r)
                    for (int tt = 0; tt < feat_w; ++tt) {
                        float v = clampf(dst[(size_t)r * feat_w + tt], 0.0f, 1.0f);
                        rgb_out[((size_t)(y0 + r) * p.res + ZY_SIDE_W + tt) * nch + c] = (v * maxv + 0.5f);
                    }
            }
        } else {
            /* v2 complex-domain resize: resize (mag, mag*sin, mag*cos) linearly so spectral
               peaks survive averaging and phase is magnitude-weighted. dB conversion AFTER
               resize (dB-domain averaging crushes peaks -- measured -2 dB vs +5 dB). */
            float *dm = (float *)xmalloc(sizeof(float) * (size_t)bh * (size_t)feat_w);
            float *ds = (float *)xmalloc(sizeof(float) * (size_t)bh * (size_t)feat_w);
            float *dc = (float *)xmalloc(sizeof(float) * (size_t)bh * (size_t)feat_w);
            if (!dm || !ds || !dc) { free(dm); free(ds); free(dc); free(mg); free(sn); free(cs); free(dst); free(y); free(plane); free(band_in); spec_free(&sp); return -1; }
            for (int b = 0; b < bw; ++b)
                for (int tt = 0; tt < frames; ++tt) {
                    size_t o = (size_t)(b0 + b) * frames + tt;
                    float m = sp.mag[o] / gmax;
                    mg[(size_t)b * frames + tt] = m;
                    sn[(size_t)b * frames + tt] = m * sp.sinp[o];
                    cs[(size_t)b * frames + tt] = m * sp.cosp[o];
                }
            if (p.pred) {
                /* predictive phase: store residual phasor rho = phi - phi_prev - Omega_k.
                   Smooth/small -> survives freq resize + quantization. */
                float adv = frames > 1 ? (float)(target - 1) / (float)(frames - 1) : 0.0f;
                for (int b = 0; b < bw; ++b) {
                    float om = 6.283185307f * (float)(b0 + b) * adv / (float)p.n_fft;
                    float prev = 0.0f;
                    for (int tt = 0; tt < frames; ++tt) {
                        size_t oi = (size_t)b * frames + tt;
                        float ph = atan2f(sn[oi], cs[oi]);
                        float pred_ph = tt == 0 ? ph : prev + om;
                        float rho = tt == 0 ? ph : zy_wrap_pi(ph - pred_ph);
                        prev = tt == 0 ? ph : pred_ph + rho; /* row154 fix: was 2*ph at tt=0 */
                        float mm = mg[oi];
                        sn[oi] = mm * sinf(rho);
                        cs[oi] = mm * cosf(rho);
                    }
                }
            }
            resize2d(mg, bw, frames, dm, bh, feat_w);
            resize2d(sn, bw, frames, ds, bh, feat_w);
            resize2d(cs, bw, frames, dc, bh, feat_w);
            if (p.gate_mode & 4) {
                /* per-basin self-normalization (DADASPEC-style): each basin's
                   dB peak becomes its own full-range reference; the peak is
                   stored in the header strip so decode inverts exactly. */
                float pk = -100.0f; /* guard: bins under -100 dB are floor noise */
                for (size_t i = 0; i < (size_t)bh * (size_t)feat_w; ++i) {
                    float dbi = 20.0f * log10f(fmaxf(dm[i], 1e-7f));
                    if (dbi > pk) pk = dbi;
                }
                if (pk > 0.0f) pk = 0.0f;
                if (pk < -ZY_DB_RANGE) pk = -ZY_DB_RANGE;
                /* readability guard: magnitudes are gmax-normalized (global peak
                   = 0 dB), so bands peaking under -60 dB stay dark instead of
                   stretching their noise floor to full scale */
                if ((p.gate_mode & 1024) && pk < -60.0f) pk = -60.0f;
                basin_peak_db[k] = pk;
            }
            if (p.gate_mode & 4096) {
                int *perm = zy_hilbert_perm(bh, feat_w);
                if (perm) {
                    size_t fn = (size_t)bh * (size_t)feat_w;
                    zy_perm_apply(dm, perm, fn, 0);
                    zy_perm_apply(ds, perm, fn, 0);
                    zy_perm_apply(dc, perm, fn, 0);
                    free(perm);
                }
            }
            for (int r = 0; r < bh; ++r)
                for (int tt = 0; tt < feat_w; ++tt) {
                    size_t di = (size_t)r * feat_w + tt;
                    float m = dm[di];
                    float db = 20.0f * log10f(fmaxf(m, 1e-7f));
                    if (db < -ZY_DB_RANGE) db = -ZY_DB_RANGE;
                    if (db > 0.0f) db = 0.0f;
                    float hyp = sqrtf(ds[di] * ds[di] + dc[di] * dc[di]);
                    float s = hyp > 1e-12f ? ds[di] / hyp : 0.0f;
                    float co = hyp > 1e-12f ? dc[di] / hyp : 1.0f;
                    uint16_t *px = rgb_out + ((size_t)(y0 + r) * p.res + ZY_SIDE_W + tt) * nch;
                    float dbn = (p.gate_mode & 4)
                        ? clampf((db - basin_peak_db[k] + basin_win) / basin_win, 0.0f, 1.0f)
                        : clampf((db + ZY_DB_RANGE) / ZY_DB_RANGE, 0.0f, 1.0f);
                    float rn = (p.gate_mode & 1) ? sqrtf(dbn) : dbn; /* gamma-balanced R: codec visual balance */
                    float gg = (p.gate_mode & 2) ? clampf((db + 100.0f) / 40.0f, 0.0f, 1.0f) : 1.0f;
                    if ((p.gate_mode & 256) && !(p.gate_mode & 32) && !(p.gate_mode & 64) && !(p.gate_mode & 128)) {
                        /* YCbCr-native: Y=guard-banded mag, Cb/Cr = phasor * AMP;
                           RGB = inverse JFIF. Cb/Cr made 2x2-constant below so
                           4:2:0 averaging is identity (research: flat chroma
                           subsamples lossless); Y carries per-pixel detail. */
                        float ycamp = (p.gate_mode & 512) ? (70.0f / 255.0f) : (50.0f / 255.0f);
                        float ylo = (p.gate_mode & 512) ? 0.24f : 0.19f;
                        float yspan = (p.gate_mode & 512) ? 0.52f : 0.62f;
                        float y01 = ylo + yspan * rn;
                        float cb01 = 0.50196f + gg * s * ycamp;
                        float cr01 = 0.50196f + gg * co * ycamp;
                        float r01 = y01 + 1.402f * (cr01 - 0.50196f);
                        float g01 = y01 - 0.344136f * (cb01 - 0.50196f) - 0.714136f * (cr01 - 0.50196f);
                        float b01 = y01 + 1.772f * (cb01 - 0.50196f);
                        px[0] = (uint16_t)(clampf(r01, 0.0f, 1.0f) * maxv + 0.5f);
                        px[1] = (uint16_t)(clampf(g01, 0.0f, 1.0f) * maxv + 0.5f);
                        px[2] = (uint16_t)(clampf(b01, 0.0f, 1.0f) * maxv + 0.5f);
                        if (nch == 4) px[3] = (uint16_t)maxv;
                    } else if ((p.gate_mode & 128) && !(p.gate_mode & 32) && !(p.gate_mode & 64)) {
                        /* blockchroma: px=[sin, mag, cos]; mag rides G (0.587 luma
                           weight), phasor planes made 2x2-block-constant below so
                           4:2:0 chroma averaging is lossless. Beat subsampling. */
                        px[0] = (uint16_t)(clampf(gg * (s * 0.5f + 0.5f), 0.0f, 1.0f) * maxv + 0.5f);
                        px[1] = (uint16_t)(rn * maxv + 0.5f);
                        px[2] = (uint16_t)(clampf(gg * (co * 0.5f + 0.5f), 0.0f, 1.0f) * maxv + 0.5f);
                        if (nch == 4) px[3] = (uint16_t)maxv;
                    } else if ((p.gate_mode & 64) && !(p.gate_mode & 32)) {
                        /* grey-magnitude: R=G=B=mag -> survives 4:2:0 luma-only */
                        px[0] = (uint16_t)(rn * maxv + 0.5f);
                        px[1] = px[0]; px[2] = px[0];
                        if (nch == 4) px[3] = (uint16_t)maxv;
                    } else if ((p.gate_mode & 32) && nch == 4) {
                        /* thermal identity: RGB = plasma(dbn) or cividis(dbn), A = phase angle */
                        float tr, tg, tb;
                        if (p.gate_mode & 8192) plasma_oklab_rgb(dbn, &tr, &tg, &tb);
                        else if (p.gate_mode & 131072) turbo_rgb(dbn, &tr, &tg, &tb);
                        else if (p.gate_mode & 16384) viridis_rgb(dbn, &tr, &tg, &tb);
                        else if (p.gate_mode & 32768) magma_rgb(dbn, &tr, &tg, &tb);
                        else if (p.gate_mode & 65536) inferno_rgb(dbn, &tr, &tg, &tb);
                        else if (p.gate_mode & 262144) cubehelix_rgb(dbn, &tr, &tg, &tb); /* row193 */
                        else if (p.gate_mode & 524288) plasma_canon_rgb(dbn, &tr, &tg, &tb); /* row193 */
                        else if (p.gate_mode & 2048) cividis_rgb(dbn, &tr, &tg, &tb);
                        else plasma_rgb(dbn, &tr, &tg, &tb);
                        px[0] = (uint16_t)(tr * maxv + 0.5f);
                        px[1] = (uint16_t)(tg * maxv + 0.5f);
                        px[2] = (uint16_t)(tb * maxv + 0.5f);
                        float ang = atan2f(s, co); /* [-pi, pi] */
                        px[3] = (uint16_t)(clampf((ang + 3.14159265f) / 6.28318530f, 0.0f, 1.0f) * maxv + 0.5f);
                    } else {
                    px[0] = (uint16_t)(rn * maxv + 0.5f);
                    px[1] = (uint16_t)(clampf(gg * (s * 0.5f + 0.5f), 0.0f, 1.0f) * maxv + 0.5f);
                    px[2] = (uint16_t)(clampf(gg * (co * 0.5f + 0.5f), 0.0f, 1.0f) * maxv + 0.5f);
                    }
                    if (nch == 4 && !(p.gate_mode & 32)) {
                        float resid = 1.0f;
                        if (p.alpha_mode && p.depth == 8) {
                            float step = ZY_DB_RANGE / 255.0f;
                            float q01 = floorf(dbn * 255.0f + 0.5f) / 255.0f;
                            float dq_db = q01 * ZY_DB_RANGE - ZY_DB_RANGE;
                            resid = clampf(0.5f + (db - dq_db) / step, 0.0f, 1.0f);
                        }
                        px[3] = (uint16_t)(resid * maxv + 0.5f);
                    }
                }
            free(dm); free(ds); free(dc);
        }
        free(mg); free(sn); free(cs); free(dst);
    }

    if ((p.gate_mode & 128) && !p.legacy) {
        /* make phasor planes (px0, px2) constant per 2x2 block in feat area:
           JFIF 4:2:0 averages chroma 2x2 -> identity on block-constant data */
        for (int yy = ZY_HEADER_H; yy + 1 < p.res - ZY_HEADER_H; yy += 2)
            for (int xx = ZY_SIDE_W; xx + 1 < p.res - ZY_SIDE_W; xx += 2) {
                unsigned a0 = 0, a2 = 0;
                for (int dy = 0; dy < 2; ++dy)
                    for (int dx = 0; dx < 2; ++dx) {
                        uint16_t *q = rgb_out + ((size_t)(yy + dy) * p.res + xx + dx) * nch;
                        a0 += q[0]; a2 += q[2];
                    }
                uint16_t m0 = (uint16_t)(a0 / 4), m2 = (uint16_t)(a2 / 4);
                for (int dy = 0; dy < 2; ++dy)
                    for (int dx = 0; dx < 2; ++dx) {
                        uint16_t *q = rgb_out + ((size_t)(yy + dy) * p.res + xx + dx) * nch;
                        q[0] = m0; q[2] = m2;
                    }
            }
    }

    {
        int ycstep = (p.gate_mode & 512) ? 8 : ((p.gate_mode & 256) ? 2 : 0);
        if (ycstep && !p.legacy) {
            /* chroma constant per ycstep block (Y untouched): fancy-downsample
               leakage confined to borders, chroma DCT = DC-only at step 8 */
            float amp8 = (70.0f / 255.0f);
            for (int yy = ZY_HEADER_H; yy + ycstep - 1 < p.res - ZY_HEADER_H; yy += ycstep)
                for (int xx = ZY_SIDE_W; xx + ycstep - 1 < p.res - ZY_SIDE_W; xx += ycstep) {
                    float cb = 0.0f, cr = 0.0f, ys[64];
                    int k = 0;
                    for (int dy = 0; dy < ycstep; ++dy)
                        for (int dx = 0; dx < ycstep; ++dx) {
                            const uint16_t *q = rgb_out + ((size_t)(yy + dy) * p.res + xx + dx) * nch;
                            float r = (float)q[0] / maxv, g = (float)q[1] / maxv, b = (float)q[2] / maxv;
                            cb += -0.168736f * r - 0.331264f * g + 0.5f * b + 0.50196f;
                            cr += 0.5f * r - 0.418688f * g - 0.081312f * b + 0.50196f;
                            ys[k++] = 0.299f * r + 0.587f * g + 0.114f * b;
                        }
                    float n = (float)(ycstep * ycstep);
                    cb /= n; cr /= n;
                    if (ycstep == 8) {
                        float dvb = cb - 0.50196f, dvr = cr - 0.50196f;
                        float L = sqrtf(dvb * dvb + dvr * dvr);
                        if (L > 1e-5f) {
                            float gain = amp8 / L; if (gain > 3.0f) gain = 3.0f;
                            cb = 0.50196f + dvb * gain; cr = 0.50196f + dvr * gain;
                        }
                    }
                    cb = clampf(cb, 0.0f, 1.0f); cr = clampf(cr, 0.0f, 1.0f);
                    k = 0;
                    for (int dy = 0; dy < ycstep; ++dy)
                        for (int dx = 0; dx < ycstep; ++dx) {
                            uint16_t *q = rgb_out + ((size_t)(yy + dy) * p.res + xx + dx) * nch;
                            float yv = ys[k++];
                            q[0] = (uint16_t)(clampf(yv + 1.402f * (cr - 0.50196f), 0.0f, 1.0f) * maxv + 0.5f);
                            q[1] = (uint16_t)(clampf(yv - 0.344136f * (cb - 0.50196f) - 0.714136f * (cr - 0.50196f), 0.0f, 1.0f) * maxv + 0.5f);
                            q[2] = (uint16_t)(clampf(yv + 1.772f * (cb - 0.50196f), 0.0f, 1.0f) * maxv + 0.5f);
                        }
                }
        }
    }

    /* chroma bar */
    {
        float *chroma = (float *)xmalloc(sizeof(float) * 12 * (size_t)frames);
        float *dst = (float *)xmalloc(sizeof(float) * (size_t)chroma_h * (size_t)feat_w);
        if (chroma && dst) {
            chroma_fill(&sp, &p, chroma);
            float cmax = 0.0f;
            for (int i = 0; i < 12 * frames; ++i) if (chroma[i] > cmax) cmax = chroma[i];
            if (cmax > 0) for (int i = 0; i < 12 * frames; ++i) chroma[i] /= cmax;
            resize2d(chroma, 12, frames, dst, chroma_h, feat_w);
            for (int r = 0; r < chroma_h; ++r)
                for (int t = 0; t < feat_w; ++t) {
                    float v = clampf(dst[(size_t)r * feat_w + t], 0.0f, 1.0f);
                    float rr, gg, bb;
                    hsv2rgb(v, 0.85f, 0.95f, &rr, &gg, &bb);
                    int chroma_y0 = p.legacy ? 9 * chroma_h : p.res - chroma_h;
                    uint16_t *px = rgb_out + ((size_t)(chroma_y0 + r) * p.res + ZY_SIDE_W + t) * nch;
                    px[0] = (rr * maxv); px[1] = (gg * maxv); px[2] = (bb * maxv);
                }
        }
        free(chroma); free(dst);
    }

    /* time-sync markers: 16 ticks across the chroma strip, tick k has height
       2+k px (white) -- humans/AI can locate position + recover crop/scale
       even when the tile is resized or JPEG-mangled. Decorative (decode
       ignores chroma), drawn in both layouts. */
    {
        int chroma_y0 = p.legacy ? 9 * chroma_h : p.res - chroma_h;
        for (int k = 0; k < 16; ++k) {
            int col = feat_w > 1 ? k * (feat_w - 1) / 15 : 0;
            int hgt = 2 + k;
            if (hgt > chroma_h) hgt = chroma_h;
            for (int r = 0; r < hgt; ++r)
                for (int dx = 0; dx < 3; ++dx) {
                    int tt = col + dx;
                    if (tt >= feat_w) continue;
                    uint16_t *px = rgb_out + ((size_t)(chroma_y0 + r) * p.res + ZY_SIDE_W + tt) * nch;
                    px[0] = (uint16_t)maxv; px[1] = (uint16_t)maxv; px[2] = (uint16_t)maxv;
                }
        }
    }

    if (!p.legacy) {
        /* vision furniture v2 (zero TF damage): QR-style finders in the free
           top header strip after basin-peak blocks (x>=336), BR finder over
           right-sidebar bottom rows (peak decoder reads FIRST rows only);
           per-second ticks in the bottom strip over the chroma bar (viz
           only, decoder never reads it). Asymmetry locks orientation. */
        struct { int x, y, s; } fd[4] = {
            {336, 0, 16}, {358, 0, 16}, {380, 2, 12},
            {p.res - 16, p.res - 16, 16}};
        for (int fi = 0; fi < 4; ++fi) {
            if (fi < 3 && p.res < 512) continue;
            int s = fd[fi].s;
            for (int dy = 0; dy < s; ++dy)
                for (int dx = 0; dx < s; ++dx) {
                    float mx = (float)dx * 7.0f / s, my = (float)dy * 7.0f / s;
                    float md = mx < my ? mx : my;
                    float md2 = 6.0f - mx < 6.0f - my ? 6.0f - mx : 6.0f - my;
                    if (md2 < md) md = md2;
                    int white = (md >= 1.0f && md < 2.0f) || (md >= 5.0f && md < 6.0f);
                    uint16_t *q = rgb_out + ((size_t)(fd[fi].y + dy) * p.res + fd[fi].x + dx) * nch;
                    q[0] = q[1] = q[2] = white ? (uint16_t)maxv : 0;
                    if (nch == 4) q[3] = (uint16_t)maxv;
                }
        }
        /* calibration ramp: horizontal gradient + gray patches in the free
           top strip right of the finders (viz only) -- exposure/white-point
           reference for human/VLM readers after resize or recompression */
        if (p.res >= 512) {
            int x0 = 400, x1 = p.res - 16;
            for (int xx = x0; xx < x1; ++xx) {
                float u = (float)(xx - x0) / (float)(x1 - x0 > 0 ? x1 - x0 : 1);
                float rr, gg, bb;
                plasma_rgb(u, &rr, &gg, &bb);
                for (int yy = 0; yy < 16; ++yy) {
                    uint16_t *q = rgb_out + ((size_t)yy * p.res + xx) * nch;
                    q[0] = (uint16_t)(rr * maxv + 0.5f);
                    q[1] = (uint16_t)(gg * maxv + 0.5f);
                    q[2] = (uint16_t)(bb * maxv + 0.5f);
                    if (nch == 4) q[3] = (uint16_t)maxv;
                }
            }
            for (int pi_ = 0; pi_ < 4; ++pi_) {
                float gv = 0.15f + 0.25f * (float)pi_;
                for (int yy = 1; yy < 15; ++yy)
                    for (int xx = x0 + 4 + pi_ * 8; xx < x0 + 10 + pi_ * 8 && xx < x1; ++xx) {
                        uint16_t *q = rgb_out + ((size_t)yy * p.res + xx) * nch;
                        q[0] = q[1] = q[2] = (uint16_t)(gv * maxv + 0.5f);
                        if (nch == 4) q[3] = (uint16_t)maxv;
                    }
            }
        }
        /* warmth strip: per-second timbre color in the strip above the tick
           rows (viz only; decoder never reads the chroma strip). Spectral
           centroid -> color temperature: warm/low-centroid = orange,
           bright/high-centroid = blue (Essentia centroid-temperature and
           Sonicolour mappings); value = relative per-second energy. */
        {
            int nsec = (int)((n + (size_t)p.sample_rate - 1) / (size_t)p.sample_rate);
            float *cnum = (float *)xmalloc(sizeof(float) * (size_t)(nsec > 0 ? nsec : 1));
            float *cden = (float *)xmalloc(sizeof(float) * (size_t)(nsec > 0 ? nsec : 1));
            if (cnum && cden) {
                for (int s = 0; s < nsec; ++s) { cnum[s] = 0.0f; cden[s] = 0.0f; }
                for (int f = 0; f < frames; ++f) {
                    long ctr = frames > 1 ? lround((double)f * (double)(n - 1) / (double)(frames - 1)) : 0;
                    int s = (int)(ctr / p.sample_rate);
                    if (s < 0 || s >= nsec) continue;
                    for (int b = 1; b < bins; ++b) {
                        float m = sp.mag[(size_t)b * frames + f];
                        double e = (double)m * (double)m;
                        cnum[s] += (float)((double)b * e);
                        cden[s] += (float)e;
                    }
                }
                float lmax = 0.0f;
                for (int s = 0; s < nsec; ++s) if (cden[s] > lmax) lmax = cden[s];
                int ytop = p.res - chroma_h, ybot = p.res - 6;
                if (ybot > ytop + 2 && n > 1) {
                    for (int s = 0; s < nsec; ++s) {
                        int c0 = ZY_SIDE_W + (int)((double)s * p.sample_rate / (double)(n - 1) * (double)(feat_w - 1) + 0.5);
                        int c1 = ZY_SIDE_W + (int)((double)(s + 1) * p.sample_rate / (double)(n - 1) * (double)(feat_w - 1) + 0.5);
                        if (c1 <= c0) c1 = c0 + 1;
                        if (c1 > ZY_SIDE_W + feat_w) c1 = ZY_SIDE_W + feat_w;
                        float fhz = cden[s] > 0 ? (cnum[s] / cden[s]) * (float)p.sample_rate / (float)(p.n_fft > 0 ? p.n_fft : 2048) : 0.0f;
                        float w01 = 0.5f;
                        if (fhz > 1.0f) { w01 = logf(fhz / 100.0f) / logf(240.0f); if (w01 < 0) w01 = 0; if (w01 > 1) w01 = 1; }
                        float hue = 0.05f + 0.57f * w01;
                        float val = 0.25f + 0.75f * (lmax > 0 ? cden[s] / lmax : 0.0f);
                        float rr, gg, bb;
                        hsv2rgb(hue, 0.85f, val, &rr, &gg, &bb);
                        for (int yy = ytop; yy < ybot; ++yy)
                            for (int xx = c0; xx < c1; ++xx) {
                                uint16_t *q = rgb_out + ((size_t)yy * p.res + xx) * nch;
                                q[0] = (uint16_t)(rr * maxv + 0.5f);
                                q[1] = (uint16_t)(gg * maxv + 0.5f);
                                q[2] = (uint16_t)(bb * maxv + 0.5f);
                                if (nch == 4) q[3] = (uint16_t)maxv;
                            }
                    }
                }
                free(cnum); free(cden);
            } else { free(cnum); free(cden); }
        }
        /* onset spikes: per-frame spectral flux (sum of positive log-mag
           differences, ISMIR ODF standard) as white bars over the warmth
           strip (viz only). Thresholded at 15% of max so steady tones stay
           clean; ticks painted after remain visible on top. */
        {
            float *flux = (float *)xmalloc(sizeof(float) * (size_t)(frames > 0 ? frames : 1));
            if (flux) {
                float fmax = 0.0f;
                for (int f = 0; f < frames; ++f) {
                    float acc = 0.0f;
                    if (f > 0) {
                        float fm1 = 0.0f, fm0 = 0.0f;
                        for (int b = 1; b < bins; ++b) {
                            float m1 = sp.mag[(size_t)b * frames + f];
                            float m0 = sp.mag[(size_t)b * frames + f - 1];
                            if (m1 > fm1) fm1 = m1;
                            if (m0 > fm0) fm0 = m0;
                        }
                        /* masked log flux: near-empty bins oscillate wildly in
                           log domain (negative-image interference) and were
                           measured to bury true attacks (baseline ~208 vs
                           burst ~440). Only bins within 50 dB of the frame
                           peak on either frame contribute. */
                        float th1 = fm1 * 0.003f, th0 = fm0 * 0.003f;
                        for (int b = 1; b < bins; ++b) {
                            float m1 = sp.mag[(size_t)b * frames + f];
                            float m0 = sp.mag[(size_t)b * frames + f - 1];
                            if (m1 < th1 || m0 < th0) continue;
                            if (m1 > m0) acc += logf(m1 + 1e-9f) - logf(m0 + 1e-9f);
                        }
                    }
                    flux[f] = acc;
                    if (acc > fmax) fmax = acc;
                }
                /* local-adaptive threshold: draw frame f iff it is a local
                   max (within +-2) and flux exceeds max(18% of interior peak,
                   1.8x local median over +-16 frames). Global-median scaling
                   was measured to reject true bursts on pad signals (burst/
                   leakage ratio only ~2.1 with 1025-bin log flux). */
                float fpeak = 0.0f;
                for (int f = 2; f + 2 < frames; ++f) if (flux[f] > fpeak) fpeak = flux[f];
                if (getenv("ZY_DEBUG_FLUX")) {
                    /* diagnostic only: MUST NOT mutate flux[] (the old code
                       erased the top-12 onsets from the rendered tile) */
                    float *fc = (float *)xmalloc(sizeof(float) * (size_t)frames);
                    memcpy(fc, flux, sizeof(float) * (size_t)frames);
                    fprintf(stderr, "FLUX fmax=%.3f fpeak=%.3f frames=%d top:", fmax, fpeak, frames);
                    for (int k = 0; k < 12; ++k) {
                        int bi = -1; float bv = -1.0f;
                        for (int f = 2; f + 2 < frames; ++f) if (fc[f] > bv) { bv = fc[f]; bi = f; }
                        if (bi < 0) break;
                        fprintf(stderr, " %d:%.0f", bi, bv);
                        fc[bi] = -1.0f;
                    }
                    free(fc);
                    fprintf(stderr, "\n");
                }
                int ytop = p.res - chroma_h, ybot = p.res - 6;
                if (fmax > 0 && ybot > ytop + 2) {
                    for (int f = 2; f + 2 < frames && f < feat_w; ++f) {
                        float h01 = fpeak > 0 ? flux[f] / fpeak : 0.0f;
                        if (flux[f] < 0.18f * fpeak) continue;
                        {
                            float wloc[33]; int nw = 0;
                            for (int g = f - 16; g <= f + 16; ++g)
                                if (g >= 0 && g < frames) wloc[nw++] = flux[g];
                            qsort(wloc, (size_t)nw, sizeof(float), zy_cmp_f);
                            if (flux[f] < 1.8f * wloc[nw / 2]) continue;
                        }
                        if (f > 0 && flux[f] < flux[f - 1]) continue;
                        if (f + 1 < frames && flux[f] < flux[f + 1]) continue;
                        int hh = 1 + (int)(h01 * 0.9f * (float)(ybot - ytop));
                        if (hh > ybot - ytop) hh = ybot - ytop;
                        for (int yy = ytop; yy < ytop + hh; ++yy) {
                            uint16_t *q = rgb_out + ((size_t)yy * p.res + ZY_SIDE_W + f) * nch;
                            q[0] = q[1] = q[2] = (uint16_t)maxv;
                            if (nch == 4) q[3] = (uint16_t)maxv;
                        }
                    }
                }
                free(flux);
            }
        }
        for (int tsec = 0; tsec * p.sample_rate < (int)n; ++tsec) {
            int col = ZY_SIDE_W + (int)((double)tsec * p.sample_rate /
                        (double)(n - 1) * (double)(feat_w - 1) + 0.5);
            for (int dy = 0; dy < 6; ++dy)
                for (int dx = 0; dx < 2; ++dx) {
                    uint16_t *q = rgb_out + ((size_t)(p.res - 6 + dy) * p.res + col + dx) * nch;
                    q[0] = q[1] = q[2] = 0;
                    if (nch == 4) q[3] = (uint16_t)maxv;
                }
        }
    }


    /* left sidebar: mean spectrum profile (v2: tinted per band for variety) */
    {
        float *prof = (float *)xmalloc(sizeof(float) * (size_t)bins);
        if (prof) {
            float pmax = 0.0f;
            for (int b = 0; b < bins; ++b) {
                float acc = 0.0f;
                for (int t = 0; t < frames; ++t) acc += sp.mag[(size_t)b * frames + t];
                prof[b] = acc / (float)frames;
                if (prof[b] > pmax) pmax = prof[b];
            }
            if (pmax > 0) for (int b = 0; b < bins; ++b) prof[b] /= pmax;
            /* map bin -> row through the band layout: row = zone_y0 + b*zone_h/bins (v2),
               legacy: full-height mapping. Tint per band in v2, inferno-ish ramp in legacy. */
            for (int yy = 0; yy < p.res; ++yy) {
                int bin;
                int band_k = -1;
                if (p.legacy) {
                    bin = yy * bins / p.res;
                } else if (yy >= zone_y0 && yy < zone_y0 + zone_h) {
                    int rel = yy - zone_y0;
                    if (p.gate_mode & 8) rel = zone_h - 1 - rel; /* flipped freq axis */
                    bin = rel * bins / zone_h;
                } else {
                    bin = 0;
                }
                if (bin >= bins) bin = bins - 1;
                if (bin < 0) bin = 0;
                float v = prof[bin];
                float rr, gg, bb;
                if (!p.legacy && yy >= zone_y0 && yy < zone_y0 + zone_h) {
                    /* find band for this bin row */
                    for (int k = 0; k < nb; ++k) {
                        int y0, y1, b0, b1;
                        band_span(&p, nb, zone_h, bins, k, bands, &y0, &y1, &b0, &b1);
                        if (yy - zone_y0 >= y0 && yy - zone_y0 < y1) { band_k = k; break; }
                    }
                    float hue = band_k >= 0 ? (float)band_k / (float)nb : 0.0f;
                    hsv2rgb(hue, 0.75f, 0.25f + 0.75f * v, &rr, &gg, &bb);
                } else {
                    /* inferno-like ramp: black -> purple -> orange -> pale yellow */
                    float x = clampf(v, 0.0f, 1.0f);
                    rr = clampf(1.2f * x * x + 0.1f * x, 0.0f, 1.0f);
                    gg = clampf(0.85f * x * x * x, 0.0f, 1.0f);
                    bb = clampf(0.9f * (1.0f - x) * x + 0.05f, 0.0f, 1.0f);
                    if (x < 0.01f) { rr = gg = bb = 0.0f; }
                }
                for (int xx = 0; xx < ZY_SIDE_W; ++xx) {
                    uint16_t *px = rgb_out + ((size_t)yy * p.res + xx) * nch;
                    px[0] = (clampf(rr, 0, 1) * maxv);
                    px[1] = (clampf(gg, 0, 1) * maxv);
                    px[2] = (clampf(bb, 0, 1) * maxv);
                }
            }
            free(prof);
        }
    }

    /* right sidebar: original peak, uniform (decoder reads row-mean of R in first rows) */
    {
        uint16_t pv = (uint16_t)(clampf(peak, 0.0f, 1.0f) * maxv + 0.5f);
        for (int yy = 0; yy < p.res; ++yy)
            for (int xx = 0; xx < ZY_SIDE_W; ++xx) {
                uint16_t *px = rgb_out + ((size_t)yy * p.res + (p.res - ZY_SIDE_W + xx)) * nch;
                px[0] = pv; px[1] = pv; px[2] = pv;
            }
        /* v2: keep peak readable below header too (header overwrites top rows at left only) */
    }

    if ((p.gate_mode & 16) && !p.legacy) {
        /* JPEG/bitrate-survivable variant: replace the feature area with
           8x8 block-constant means (aligned to the feature origin).
           DCT compression then mostly preserves the values; phase is
           abandoned (decode reconstructs it with GL from magnitude). */
        int fx0 = ZY_SIDE_W, fy0 = zone_y0, fx1 = ZY_SIDE_W + feat_w, fy1 = zone_y0 + zone_h;
        for (int by = fy0; by < fy1; by += 8)
            for (int bx = fx0; bx < fx1; bx += 8) {
                int bw2 = fx1 - bx < 8 ? fx1 - bx : 8, bh2 = fy1 - by < 8 ? fy1 - by : 8;
                float acc[4] = {0, 0, 0, 0};
                for (int yy = by; yy < by + bh2; ++yy)
                    for (int xx = bx; xx < bx + bw2; ++xx) {
                        const uint16_t *px = rgb_out + ((size_t)yy * p.res + xx) * (size_t)nch;
                        for (int c = 0; c < nch; ++c) acc[c] += (float)px[c];
                    }
                float inv = 1.0f / (float)(bw2 * bh2);
                for (int yy = by; yy < by + bh2; ++yy)
                    for (int xx = bx; xx < bx + bw2; ++xx) {
                        uint16_t *px = rgb_out + ((size_t)yy * p.res + xx) * (size_t)nch;
                        for (int c = 0; c < nch; ++c) px[c] = (uint16_t)(acc[c] * inv + 0.5f);
                    }
            }
    }
    if (!p.legacy) header_write(rgb_out, p.res, nch, maxv, &p, nb, basin_peak_db);

    free(y); free(plane); free(band_in); spec_free(&sp);
    return 0;
}

/* ---------------- decode ---------------- */

static int decode_core(const ZephyrParams *p_in, const uint16_t *rgb, float *samples_out)
{
    ZephyrParams p = *p_in;
    int nch = (p.channels >= 4) ? 4 : 3;
    float maxv = (p.depth == 16) ? 65535.0f : 255.0f;
    /* v2 posters are self-describing: adopt header params when present */
    int hdr_ok = header_read(rgb, p.res, nch, maxv, &p);
    (void)hdr_ok;
    if (p_in->gl_iters > 0) p.gl_iters = p_in->gl_iters; /* caller GL count wins over encode-time stored value */
    if (p.gl_iters == 0 && !p.legacy && !getenv("ZY_NO_GL")) p.gl_iters = 8; /* row148: GL8 default for v2 decode (logspec halved @512 measured) */
    const BandDef *bands = p.legacy ? bands_legacy : bands_v2;
    int nb = p.legacy ? 5 : 9;
    int bins = p.n_fft / 2 + 1;
    int feat_w = p.res - 2 * ZY_SIDE_W;
    size_t target = (size_t)p.sample_rate * (size_t)p.duration_secs;
    int hop = (int)(target / (size_t)(feat_w > 0 ? feat_w : 1));
    if (hop < 1) hop = 1;
    int frames = feat_w; /* decoder works in image columns; ISTFT hop matches encoder grid */

    /* peak from right sidebar (mean of R over first rows, as original) */
    float peak = 0.0f;
    {
        int rows = 16 < p.res ? 16 : p.res;
        float acc = 0.0f;
        for (int yy = 0; yy < rows; ++yy)
            for (int xx = 0; xx < ZY_SIDE_W; ++xx)
                acc += (float)rgb[((size_t)yy * p.res + (p.res - ZY_SIDE_W + xx)) * nch];
        peak = acc / (float)(rows * ZY_SIDE_W) / maxv;
    }

    int header_h = p.legacy ? 0 : ZY_HEADER_H;
    int chroma_h = p.res / ZY_BARS;
    int zone_y0 = header_h;
    int zone_h = p.res - header_h - chroma_h;
    int legacy_zone_h = (p.res / ZY_BARS) * ZY_BARS; /* legacy: 10 bars over full height (Python-exact) */

    Spec sp; memset(&sp, 0, sizeof sp);
    sp.mag = (float *)calloc((size_t)bins * (size_t)frames, sizeof(float));
    sp.sinp = (float *)calloc((size_t)bins * (size_t)frames, sizeof(float));
    sp.cosp = (float *)calloc((size_t)bins * (size_t)frames, sizeof(float));
    if (!sp.mag || !sp.sinp || !sp.cosp) { spec_free(&sp); return -1; }
    sp.bins = bins; sp.frames = frames;

    /* basin-norm inverse offsets (header blocks 11..): dbn_eff = dbn + off[k] */
    float basin_off[16];
    for (int k = 0; k < 16; ++k) basin_off[k] = 0.0f;
    float basin_win_dec = 100.0f;
    if (p.res >= 128) {   /* misc block (30 @16px / 20 @8px / 20 @4px): basin window bit2 = 50 dB (gate1024) */
        int hbw = zy_hdr_bw(p.res);
        float sc2 = maxv / 255.0f; float sum30 = 0.0f;
        int mblk = zy_hdr_misc_blk(p.res) * hbw;
        for (int yy = 0; yy < ZY_HEADER_H; ++yy)
            for (int xx = 0; xx < hbw; ++xx)
                sum30 += (float)rgb[((size_t)yy * p.res + mblk + xx) * (size_t)nch];
        int mv30 = (int)(sum30 / (ZY_HEADER_H * hbw) / sc2 + 0.5f);
        if (mv30 & 4) basin_win_dec = 50.0f; /* bit2 of nibble (old code 5 = 0101) */
    }
    if ((p.gate_mode & 4) && hdr_ok)
        for (int k = 0; k < nb && k < 16; ++k) {
            int hbw = zy_hdr_bw(p.res);
            const uint16_t *px = rgb + ((size_t)8 * p.res + (11 + k) * hbw + hbw / 2) * (size_t)nch;
            basin_off[k] = (float)px[0] / maxv - 1.0f;
        }

    for (int k = 0; k < nb; ++k) {
        int y0, y1, b0, b1;
        if (p.legacy) {
            int dy0, dy1;
            band_span(&p, nb, legacy_zone_h, bins, k, bands, &dy0, &dy1, &b0, &b1);
            y0 = dy0; y1 = dy1; /* Python-exact rows */
        } else {
            band_span(&p, nb, zone_h, bins, k, bands, &y0, &y1, &b0, &b1);
            y0 += zone_y0; y1 += zone_y0;
        }
        int bh = y1 - y0, bw = b1 - b0;
        if (bh <= 0 || bw <= 0) continue;
        float *srcs[3];
        float *dsts[3];
        float *dec_c = (float *)xmalloc(sizeof(float) * (size_t)bw * (size_t)frames);
        float *dec_s = (float *)xmalloc(sizeof(float) * (size_t)bw * (size_t)frames);
        float *dec_m = (float *)xmalloc(sizeof(float) * (size_t)bw * (size_t)frames);
        if (!dec_c || !dec_s || !dec_m) {
            free(dec_c); free(dec_s); free(dec_m); spec_free(&sp); return -1;
        }
        /* extract normalized planes from image */
        float *imgp[3];
        for (int c = 0; c < 3; ++c) {
            imgp[c] = (float *)xmalloc(sizeof(float) * (size_t)bh * (size_t)feat_w);
            if (!imgp[c]) {
                for (int j = 0; j < c; ++j) free(imgp[j]);
                free(dec_c); free(dec_s); free(dec_m); spec_free(&sp); return -1;
            }
            for (int r = 0; r < bh; ++r)
                for (int t = 0; t < feat_w; ++t)
                    imgp[c][(size_t)r * feat_w + t] =
                        (float)rgb[((size_t)(y0 + r) * p.res + ZY_SIDE_W + t) * nch + c] / maxv;
        }
        float *imgp3 = NULL;
        if (!p.legacy && nch == 4 && ((p.alpha_mode && p.depth == 8) || (p.gate_mode & 32))) {
            imgp3 = (float *)xmalloc(sizeof(float) * (size_t)bh * (size_t)feat_w);
            if (imgp3)
                for (int r = 0; r < bh; ++r)
                    for (int tt = 0; tt < feat_w; ++tt)
                        imgp3[(size_t)r * feat_w + tt] =
                            (float)rgb[((size_t)(y0 + r) * p.res + ZY_SIDE_W + tt) * nch + 3] / maxv;
        }
        if (p.gate_mode & 4096) {
            int *perm = zy_hilbert_perm(bh, feat_w);
            if (perm) {
                size_t fn = (size_t)bh * (size_t)feat_w;
                for (int c = 0; c < 3; ++c) zy_perm_apply(imgp[c], perm, fn, 1);
                if (imgp3) zy_perm_apply(imgp3, perm, fn, 1);
                free(perm);
            }
        }
        if (p.legacy) {
            if (p.gate_mode & 16) { /* jpeg-safe: stored phasor is block-mean mush:
                   replace with neutral (sin,cos)=(0,1) so decode derives
                   magnitude-weighted zero phase; GL seed then rebuilds. */
                size_t fn = (size_t)bh * (size_t)feat_w;
                for (size_t i = 0; i < fn; ++i) { imgp[1][i] = 0.0f; imgp[2][i] = imgp[0][i]; }
            }
            srcs[0] = imgp[0]; srcs[1] = imgp[1]; srcs[2] = imgp[2];
            dsts[0] = dec_m; dsts[1] = dec_s; dsts[2] = dec_c;
            for (int c = 0; c < 3; ++c) resize2d(srcs[c], bh, feat_w, dsts[c], bw, frames);
            for (int b = 0; b < bw; ++b)
                for (int tt = 0; tt < frames; ++tt) {
                    size_t o = (size_t)(b0 + b) * frames + tt;
                    float dbn = clampf(dec_m[(size_t)b * frames + tt], 0.0f, 1.0f);
                    float db = dbn * ZY_DB_RANGE - ZY_DB_RANGE;   /* [-140, 0] */
                    sp.mag[o] = powf(10.0f, db / 20.0f);
                    sp.sinp[o] = clampf(dec_s[(size_t)b * frames + tt] * 2.0f - 1.0f, -1.0f, 1.0f);
                    sp.cosp[o] = clampf(dec_c[(size_t)b * frames + tt] * 2.0f - 1.0f, -1.0f, 1.0f);
                }
        } else {
            if (p.gate_mode & 128) { float *tm = imgp[0]; imgp[0] = imgp[1]; imgp[1] = tm; }
            if (p.gate_mode & (256 | 512)) {
                /* RGB -> (mag, sin-enc, cos-enc): forward JFIF, unguard Y, scale chroma */
                const float AMP = (p.gate_mode & 512) ? (70.0f / 255.0f) : (50.0f / 255.0f);
                const float YLO = (p.gate_mode & 512) ? 0.24f : 0.19f;
                const float YSPAN = (p.gate_mode & 512) ? 0.52f : 0.62f;
                size_t fn = (size_t)bh * (size_t)feat_w;
                for (size_t ii = 0; ii < fn; ++ii) {
                    float r = imgp[0][ii], g = imgp[1][ii], b = imgp[2][ii];
                    float yv = 0.299f * r + 0.587f * g + 0.114f * b;
                    float cb = -0.168736f * r - 0.331264f * g + 0.5f * b + 0.50196f;
                    float cr = 0.5f * r - 0.418688f * g - 0.081312f * b + 0.50196f;
                    imgp[0][ii] = clampf((yv - YLO) / YSPAN, 0.0f, 1.0f);
                    imgp[1][ii] = clampf(0.5f + 0.5f * ((cb - 0.50196f) / AMP), 0.0f, 1.0f);
                    imgp[2][ii] = clampf(0.5f + 0.5f * ((cr - 0.50196f) / AMP), 0.0f, 1.0f);
                }
            }
            /* v2 inverse of the complex-domain resize: build (mag, mag*sin, mag*cos)
               planes at image res, resize linearly, derive mag + phase. */
            for (int r = 0; r < bh; ++r)
                for (int tt = 0; tt < feat_w; ++tt) {
                    size_t ii = (size_t)r * feat_w + tt;
                    float dbn = clampf(imgp[0][ii], 0.0f, 1.0f);
                    float therm_s = 0.0f, therm_c = 1.0f; int therm_on = 0;
                    if ((p.gate_mode & 32) && imgp3) {
                        dbn = (p.gate_mode & 8192)
                            ? plasma_oklab_invert(imgp[0][ii], imgp[1][ii], imgp[2][ii])
                            : (p.gate_mode & 32768)
                            ? zy_ramp_invert(magma_rgb, imgp[0][ii], imgp[1][ii], imgp[2][ii])
                            : (p.gate_mode & 65536)
                            ? zy_ramp_invert(inferno_rgb, imgp[0][ii], imgp[1][ii], imgp[2][ii])
                            : (p.gate_mode & 131072)
                            ? zy_ramp_invert(turbo_rgb, imgp[0][ii], imgp[1][ii], imgp[2][ii])
                            : (p.gate_mode & 262144)
                            ? zy_ramp_invert(cubehelix_rgb, imgp[0][ii], imgp[1][ii], imgp[2][ii])
                            : (p.gate_mode & 524288)
                            ? zy_ramp_invert(plasma_canon_rgb, imgp[0][ii], imgp[1][ii], imgp[2][ii])
                            : (p.gate_mode & 16384)
                            ? viridis_invert(imgp[0][ii], imgp[1][ii], imgp[2][ii])
                            : (p.gate_mode & 2048)
                            ? cividis_invert(imgp[0][ii], imgp[1][ii], imgp[2][ii])
                            : plasma_invert(imgp[0][ii], imgp[1][ii], imgp[2][ii]);
                        float ang = imgp3[ii] * 6.28318530f - 3.14159265f;
                        therm_s = sinf(ang); therm_c = cosf(ang); therm_on = 1;
                    }
                    if (p.gate_mode & 1) dbn = dbn * dbn; /* gamma inverse */
                    if (imgp3 && !(p.gate_mode & 32)) dbn = clampf(dbn + (imgp3[ii] - 0.5f) / 255.0f, 0.0f, 1.0f);
                    if (p.gate_mode & 4) dbn = clampf(dbn * (basin_win_dec / ZY_DB_RANGE) + basin_off[k], 0.0f, 1.0f); /* basin-norm inverse: window under basin peak */
                    float m = powf(10.0f, (dbn * ZY_DB_RANGE - ZY_DB_RANGE) / 20.0f);
                    float s, co;
                    if (p.gate_mode & 64) { s = 0.0f; co = 1.0f; }
                    else if (therm_on) { s = therm_s; co = therm_c; }
                    else if (p.gate_mode & 2) {
                        float dbv = dbn * ZY_DB_RANGE - ZY_DB_RANGE; /* effective global dB (post basin-offset) */
                        float g2 = clampf((dbv + 100.0f) / 40.0f, 0.0f, 1.0f);
                        if (g2 > 1e-3f) {
                            s = clampf(2.0f * (imgp[1][ii] / g2) - 1.0f, -1.0f, 1.0f);
                            co = clampf(2.0f * (imgp[2][ii] / g2) - 1.0f, -1.0f, 1.0f);
                        } else { s = 0.0f; co = 1.0f; }
                    } else {
                        s = clampf(imgp[1][ii] * 2.0f - 1.0f, -1.0f, 1.0f);
                        co = clampf(imgp[2][ii] * 2.0f - 1.0f, -1.0f, 1.0f);
                    }
                    imgp[0][ii] = m; imgp[1][ii] = m * s; imgp[2][ii] = m * co;
                }
            srcs[0] = imgp[0]; srcs[1] = imgp[1]; srcs[2] = imgp[2];
            dsts[0] = dec_m; dsts[1] = dec_s; dsts[2] = dec_c;
            for (int c = 0; c < 3; ++c) resize2d(srcs[c], bh, feat_w, dsts[c], bw, frames);
            float adv = frames > 1 ? (float)(target - 1) / (float)(frames - 1) : 0.0f;
            for (int b = 0; b < bw; ++b) {
                float om = 6.283185307f * (float)(b0 + b) * adv / (float)p.n_fft;
                float phiprev = 0.0f;
                for (int tt = 0; tt < frames; ++tt) {
                    size_t o = (size_t)(b0 + b) * frames + tt;
                    size_t ii = (size_t)b * frames + tt;
                    float hyp = sqrtf(dec_s[ii] * dec_s[ii] + dec_c[ii] * dec_c[ii]);
                    sp.mag[o] = dec_m[ii] > 0.0f ? dec_m[ii] : 0.0f;
                    if (p.pred) {
                        float rho = atan2f(dec_s[ii], dec_c[ii]);
                        float phi = tt == 0 ? rho : phiprev + om + rho;
                        phiprev = tt == 0 ? phi : phiprev + om + rho;
                        sp.sinp[o] = sinf(phi);
                        sp.cosp[o] = cosf(phi);
                    } else {
                        sp.sinp[o] = hyp > 1e-12f ? dec_s[ii] / hyp : 0.0f;
                        sp.cosp[o] = hyp > 1e-12f ? dec_c[ii] / hyp : 1.0f;
                    }
                }
            }
        }
        for (int c = 0; c < 3; ++c) free(imgp[c]);
        free(imgp3);
        free(dec_c); free(dec_s); free(dec_m);
    }

    if ((p.gate_mode & 16) && p.gl_iters == 0) p.gl_iters = 16; /* jpeg-safe needs GL phase */
    if (p.gl_iters > 0) gl_polish(&sp, p.n_fft, hop, target, p.gl_iters, p.legacy ? 0 : 1);

    if (p.legacy) {
        if (istft_run(&sp, p.n_fft, hop, target, samples_out)) { spec_free(&sp); return -1; }
    } else {
        if (istft_run_map(&sp, p.n_fft, target, samples_out)) { spec_free(&sp); return -1; }
    }

    float cur = 0.0f;
    for (size_t i = 0; i < target; ++i) { float a = fabsf(samples_out[i]); if (a > cur) cur = a; }
    if (cur > 1e-9f && peak > 0.0f) {
        float g = peak / cur;
        for (size_t i = 0; i < target; ++i) samples_out[i] *= g;
    }
    spec_free(&sp);
    return 0;
}

/* ---------------- public wrappers ---------------- */


/* ---- quaternion stereo pack (Q2): per TF bin Q = X_L + j*X_R ----
   Components (ReL, ImL, ReR, ImR) stored offset-binary in an RGBA16
   rectangular image (W = frames, H = bins; bass at bottom).
   Exact-pair decode: components separate losslessly (16-bit quant).
   Global peak scale stored in the first row's first pixels (magic 'Q','Z'
   + scale as float bits spread over 4 pixels x 16 bit). */
int zephyr_encode_quat(const ZephyrParams *p, const float *chL, const float *chR,
                       size_t n, uint16_t *out_rgba16, int *W, int *H)
{
    int frames = p->res - 2 * ZY_SIDE_W;
    int bins = p->n_fft / 2 + 1;
    if (frames < 16 || !out_rgba16) return -1;
    /* row165: COLA guard mirroring encode_core (row152): hop = n/frames;
       hop > n_fft measured dead (quat dur30 res1024 hop1451 SNR 2.9dB) */
    {
        long hopq = frames > 0 ? (long)(n / (size_t)frames) : 0;
        if (hopq > p->n_fft) {
            fprintf(stderr, "zephyr: quat duration too long for one tile: hop %ld > n_fft %d (res %d); use smaller --dur or larger --res\n", hopq, p->n_fft, p->res);
            return -1;
        }
        if (hopq > p->n_fft / 2)
            fprintf(stderr, "zephyr: warning: quat hop %ld > n_fft/2 %d (COLA degraded zone)\n", hopq, p->n_fft / 2);
    }
    Spec sl, sr2;
    memset(&sl, 0, sizeof sl); memset(&sr2, 0, sizeof sr2);
    if (stft_run_map(chL, n, p->n_fft, frames, &sl)) return -1;
    if (stft_run_map(chR, n, p->n_fft, frames, &sr2)) { spec_free(&sl); return -1; }
    float peak = 0.0f;
    for (int i = 0; i < bins * frames; ++i) {
        float a = fabsf(sl.cosp[i] * 0.0f); /* placeholder no-op */
        (void)a;
        float m1 = sl.mag[i], m2 = sr2.mag[i];
        float rl = m1 * sl.cosp[i], il = m1 * sl.sinp[i];
        float rr = m2 * sr2.cosp[i], ir = m2 * sr2.sinp[i];
        float mx = fmaxf(fmaxf(fabsf(rl), fabsf(il)), fmaxf(fabsf(rr), fabsf(ir)));
        if (mx > peak) peak = mx;
    }
    if (peak <= 0.0f) peak = 1.0f;
    for (int b = 0; b < bins; ++b) {
        int row = bins - 1 - b; /* bass at bottom */
        for (int f = 0; f < frames; ++f) {
            size_t o = (size_t)b * frames + f;
            float comp[4];
            comp[0] = sl.mag[o] * sl.cosp[o];
            comp[1] = sl.mag[o] * sl.sinp[o];
            comp[2] = sr2.mag[o] * sr2.cosp[o];
            comp[3] = sr2.mag[o] * sr2.sinp[o];
            uint16_t *px = out_rgba16 + ((size_t)row * frames + f) * 4;
            for (int c = 0; c < 4; ++c) {
                float v = clampf(comp[c] / peak * 0.5f + 0.5f, 0.0f, 1.0f);
                px[c] = (uint16_t)(v * 65535.0f + 0.5f);
            }
        }
    }
    /* header: row 0 pixels 0..4 = 'Q','Z', scale float bits (2 px), frames lo/hi */
    {
        uint16_t *r0 = out_rgba16;
        uint32_t bits; memcpy(&bits, &peak, 4);
        r0[0 * 4 + 0] = (uint16_t)'Q' * 257; r0[1 * 4 + 0] = (uint16_t)'Z' * 257;
        r0[0 * 4 + 1] = (uint16_t)(bits & 0xFFFF); r0[0 * 4 + 2] = (uint16_t)(bits >> 16);
        r0[0 * 4 + 3] = (uint16_t)(frames & 0xFFFF); r0[1 * 4 + 3] = (uint16_t)(frames >> 16);
    }
    *W = frames; *H = bins;
    spec_free(&sl); spec_free(&sr2);
    return 0;
}

int zephyr_decode_quat(const ZephyrParams *p, const uint16_t *rgba16, int W, int H,
                       float *outL, float *outR, size_t n)
{
    int frames = W, bins = H;
    if (frames < 16 || bins < 2) return -1;
    if (rgba16[0] != (uint16_t)'Q' * 257 || rgba16[4] != (uint16_t)'Z' * 257) return -1;
    uint32_t bits = (uint32_t)rgba16[1] | ((uint32_t)rgba16[2] << 16);
    float peak; memcpy(&peak, &bits, 4);
    if (!isfinite(peak) || peak <= 0.0f || peak > 1e6f) return -1; /* row189: corrupt header must never emit NaN audio */
    Spec sl, sr2;
    memset(&sl, 0, sizeof sl); memset(&sr2, 0, sizeof sr2);
    sl.bins = bins; sl.frames = frames; sr2.bins = bins; sr2.frames = frames;
    sl.mag = (float *)xmalloc(sizeof(float) * (size_t)bins * (size_t)frames);
    sl.sinp = (float *)xmalloc(sizeof(float) * (size_t)bins * (size_t)frames);
    sl.cosp = (float *)xmalloc(sizeof(float) * (size_t)bins * (size_t)frames);
    sr2.mag = (float *)xmalloc(sizeof(float) * (size_t)bins * (size_t)frames);
    sr2.sinp = (float *)xmalloc(sizeof(float) * (size_t)bins * (size_t)frames);
    sr2.cosp = (float *)xmalloc(sizeof(float) * (size_t)bins * (size_t)frames);
    if (!sl.mag || !sl.sinp || !sl.cosp || !sr2.mag || !sr2.sinp || !sr2.cosp) {
        spec_free(&sl); spec_free(&sr2); return -1;
    }
    for (int b = 0; b < bins; ++b) {
        int row = bins - 1 - b;
        for (int f = 0; f < frames; ++f) {
            const uint16_t *px = rgba16 + ((size_t)row * frames + f) * 4;
            float rl = ((float)px[0] / 65535.0f - 0.5f) * 2.0f * peak;
            float il = ((float)px[1] / 65535.0f - 0.5f) * 2.0f * peak;
            float rr = ((float)px[2] / 65535.0f - 0.5f) * 2.0f * peak;
            float ir = ((float)px[3] / 65535.0f - 0.5f) * 2.0f * peak;
            size_t o = (size_t)b * frames + f;
            sl.mag[o] = sqrtf(rl * rl + il * il);
            sl.sinp[o] = sl.mag[o] > 1e-12f ? il / sl.mag[o] : 0.0f;
            sl.cosp[o] = sl.mag[o] > 1e-12f ? rl / sl.mag[o] : 1.0f;
            sr2.mag[o] = sqrtf(rr * rr + ir * ir);
            sr2.sinp[o] = sr2.mag[o] > 1e-12f ? ir / sr2.mag[o] : 0.0f;
            sr2.cosp[o] = sr2.mag[o] > 1e-12f ? rr / sr2.mag[o] : 1.0f;
        }
    }
    { const char *qgl = getenv("ZY_QUAT_GL"); /* row191: env-gated GL polish A/B */
      if (qgl && qgl[0] && qgl[0] != '0') {
          int it = atoi(qgl); if (it < 1) it = 1; if (it > 64) it = 64;
          gl_polish(&sl, p->n_fft, 0, n, it, 1);
          gl_polish(&sr2, p->n_fft, 0, n, it, 1);
      } }
    int rc = istft_run_map(&sl, p->n_fft, n, outL);
    if (!rc) rc = istft_run_map(&sr2, p->n_fft, n, outR);
    spec_free(&sl); spec_free(&sr2);
    return rc;
}

int zephyr_encode_gen(const ZephyrParams *p, const float *samples, size_t n, uint16_t *out)
{
    return encode_core(p, samples, n, out);
}

/* Peek duration (seconds) + sample rate from a tile header without decoding.
   Returns sr*dur samples the decoded tile will produce; 0 if no valid header. */
size_t zephyr_tile_samples(const uint16_t *rgb, int w, int nch, float maxv)
{
    int hbw = zy_hdr_bw(w);
    if (!rgb || w < hbw * 12 || nch < 1) return 0;
    uint16_t vals[12];
    /* average each 16x16 header block exactly like header_read: a single
       center-pixel peek reads lossy-transport noise and mis-sizes the
       decode buffer (heap overflow found by ASAN on WebP-roundtripped PNG) */
    for (int i = 0; i < 12; ++i) {
        float sum = 0.0f;
        for (int yy = 0; yy < ZY_HEADER_H; ++yy)
            for (int xx = 0; xx < hbw; ++xx)
                sum += (float)rgb[((size_t)yy * w + i * hbw + xx) * (size_t)nch];
        vals[i] = (uint16_t)(sum / (ZY_HEADER_H * hbw) / maxv * 255.0f + 0.5f);
    }
    if (vals[0] != 90 || vals[1] != 72) return 0; /* 'Z','H' */
    size_t sr = vals[5] ? (size_t)((vals[2] == 4) ? zy_sr_from_index(vals[5]) : vals[5] * 1000) : 48000;
    size_t dur = vals[7] ? vals[7] : 4;
    return sr * dur;
}

int zephyr_tile_sr(const uint16_t *rgb, int w, int nch, float maxv)
{
    /* header sample rate of a tile (0 if unreadable): decode paths must write
       WAVs at the TILE's rate, not CLI defaults (row89 audit bug) */
    if (!rgb || w < 16 || nch < 1) return 0;
    int hbw = zy_hdr_bw(w);
    uint16_t vals[8];
    for (int i = 0; i < 8; ++i) {
        float sum = 0.0f;
        for (int yy = 0; yy < ZY_HEADER_H; ++yy)
            for (int xx = 0; xx < hbw; ++xx)
                sum += (float)rgb[((size_t)yy * w + i * hbw + xx) * (size_t)nch];
        vals[i] = (uint16_t)(sum / (ZY_HEADER_H * hbw) / maxv * 255.0f + 0.5f);
    }
    if (vals[0] != 90 || vals[1] != 72) return 0;
    if (vals[2] == 4) return zy_sr_from_index(vals[5]);
    return vals[5] ? vals[5] * 1000 : 48000;
}

int zephyr_decode_gen(const ZephyrParams *p, const uint16_t *px, float *samples_out)
{
    return decode_core(p, px, samples_out);
}

int zephyr_encode(const ZephyrParams *p_in, const float *samples, size_t n, uint8_t *rgb_out)
{
    ZephyrParams p = *p_in;
    p.depth = 8; p.channels = 3; p.pred = 0; p.alpha_mode = 0; p.gate_mode = 0;
    uint16_t *tmp = (uint16_t *)xmalloc(sizeof(uint16_t) * (size_t)p.res * p.res * 3);
    if (!tmp) return -1;
    int rc = encode_core(&p, samples, n, tmp);
    if (!rc)
        for (size_t i = 0; i < (size_t)p.res * p.res * 3; ++i) rgb_out[i] = (uint8_t)tmp[i];
    free(tmp);
    return rc;
}

int zephyr_decode(const ZephyrParams *p_in, const uint8_t *rgb, float *samples_out)
{
    ZephyrParams p = *p_in;
    p.depth = 8; p.channels = 3;
    uint16_t *tmp = (uint16_t *)xmalloc(sizeof(uint16_t) * (size_t)p.res * p.res * 3);
    if (!tmp) return -1;
    for (size_t i = 0; i < (size_t)p.res * p.res * 3; ++i) tmp[i] = rgb[i];
    int rc = decode_core(&p, tmp, samples_out);
    free(tmp);
    return rc;
}
