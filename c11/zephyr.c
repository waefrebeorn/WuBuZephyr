/*
 * zephyr.c -- Zephyr-HD core: FFT, STFT/ISTFT, band resize, chroma, codec.
 * Pure C11 + libm. See zephyr.h for the layout contract.
 */
#include "zephyr.h"

#include <math.h>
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

static void *xmalloc(size_t n) { return malloc(n ? n : 1); }

/* ---------------- FFT (iterative radix-2) ---------------- */

static void fft_run(float *re, float *im, int n, int inverse)
{
    /* bit reversal */
    for (int i = 1, j = 0; i < n; ++i) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            float t;
            t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        float ang = 2.0f * (float)ZY_PI / (float)len * (inverse ? 1.0f : -1.0f);
        float wr = cosf(ang), wi = sinf(ang);
        for (int i = 0; i < n; i += len) {
            float cwr = 1.0f, cwi = 0.0f;
            for (int k = 0; k < len / 2; ++k) {
                int a = i + k, b = i + k + len / 2;
                float vr = re[b] * cwr - im[b] * cwi;
                float vi = re[b] * cwi + im[b] * cwr;
                re[b] = re[a] - vr; im[b] = im[a] - vi;
                re[a] += vr;        im[a] += vi;
                float nwr = cwr * wr - cwi * wi;
                cwi = cwr * wi + cwi * wr;
                cwr = nwr;
            }
        }
    }
    if (inverse) {
        float s = 1.0f / (float)n;
        for (int i = 0; i < n; ++i) { re[i] *= s; im[i] *= s; }
    }
}

/* ---------------- separable resize (area down / bilinear up) ----------------
 * src: rows_src x cols_src floats (row-major). dst: rows_dst x cols_dst.
 * Downscale uses exact area averaging (matches skimage resize anti_aliasing
 * closely enough for a codec whose decoder uses the symmetric operation);
 * upscale uses bilinear. The pair is consistent: decode(encode(x)) is stable. */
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
        fft_run(re, im, n_fft, 0);
        for (int b = 0; b < bins; ++b) {
            float r = re[b], ii = im[b];
            float m = sqrtf(r * r + ii * ii);
            float ph = atan2f(ii, r);
            size_t o = (size_t)b * frames + f;
            sp->mag[o] = m; sp->sinp[o] = sinf(ph); sp->cosp[o] = cosf(ph);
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
        fft_run(re, im, n_fft, 0);
        for (int b = 0; b < bins; ++b) {
            float r = re[b], ii = im[b];
            float m = sqrtf(r * r + ii * ii);
            float ph = atan2f(ii, r);
            size_t o = (size_t)b * frames + f;
            sp->mag[o] = m; sp->sinp[o] = sinf(ph); sp->cosp[o] = cosf(ph);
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
        fft_run(re, im, n_fft, 1);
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
        fft_run(re, im, n_fft, 1);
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
    for (int it = 0; it < iters; ++it) {
        if (use_map) { if (istft_run_map(sp, n_fft, len, y)) break; }
        else if (istft_run(sp, n_fft, hop, cap, y)) break;
        Spec ns; memset(&ns, 0, sizeof ns);
        if (use_map) { if (stft_run_map(y, len, n_fft, sp->frames, &ns)) break; }
        else if (stft_run(y, cap, n_fft, hop, &ns)) break;
        int nf = ns.frames < sp->frames ? ns.frames : sp->frames;
        for (int i = 0; i < sp->bins * nf; ++i) {
            /* keep the (possibly damaged) magnitude model, take consistent phase direction:
               blend stored sin/cos with the consistent frame's is done by re-projecting below */
            float p = atan2f(ns.sinp[i], ns.cosp[i]);
            sp->sinp[i] = sinf(p); sp->cosp[i] = cosf(p);
        }
        spec_free(&ns);
    }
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

/* v2 header strip: self-describing params. 16px blocks across the top.
 * byte values: [0]='Z' [1]='H' [2]=version [3]=res/16 lo [4]=res/16 hi
 * [5]=sr/1000 [6]=n_fft/256 [7]=duration [8]=bands [9]=flags(legacy|gl<<4) */
static void header_write(uint8_t *rgb, int w, const ZephyrParams *p, int nbands)
{
    uint8_t vals[10];
    vals[0] = 'Z'; vals[1] = 'H'; vals[2] = 2;
    vals[3] = (uint8_t)((p->res / 16) & 0xFF);
    vals[4] = (uint8_t)(((p->res / 16) >> 8) & 0xFF);
    vals[5] = (uint8_t)(p->sample_rate / 1000);
    vals[6] = (uint8_t)(p->n_fft / 256);
    vals[7] = (uint8_t)p->duration_secs;
    vals[8] = (uint8_t)nbands;
    vals[9] = (uint8_t)((p->legacy ? 1 : 0) | ((p->gl_iters > 15 ? 15 : p->gl_iters) << 4));
    for (int blk = 0; blk < 10; ++blk)
        for (int yy = 0; yy < ZY_HEADER_H; ++yy)
            for (int xx = 0; xx < 16; ++xx) {
                uint8_t *px = rgb + ((size_t)yy * w + blk * 16 + xx) * 3;
                px[0] = vals[blk]; px[1] = vals[blk]; px[2] = vals[blk];
            }
}

/* reads header; returns 1 if v2 magic found and params filled (res-dependent
 * fields overwritten), 0 otherwise (caller keeps its params = legacy path) */
static int header_read(const uint8_t *rgb, int w, ZephyrParams *p)
{
    uint8_t vals[10];
    for (int blk = 0; blk < 10; ++blk) {
        int sum = 0;
        for (int yy = 0; yy < ZY_HEADER_H; ++yy)
            for (int xx = 0; xx < 16; ++xx)
                sum += rgb[((size_t)yy * w + blk * 16 + xx) * 3];
        vals[blk] = (uint8_t)(sum / (ZY_HEADER_H * 16));
    }
    if (vals[0] != 'Z' || vals[1] != 'H' || vals[2] != 2) return 0;
    p->res = ((int)vals[3] | ((int)vals[4] << 8)) * 16;
    p->sample_rate = vals[5] * 1000;
    p->n_fft = vals[6] * 256;
    p->duration_secs = vals[7];
    p->legacy = vals[9] & 1;
    p->gl_iters = (vals[9] >> 4) & 0xF;
    return 1;
}

void zephyr_default_params(ZephyrParams *p)
{
    p->sample_rate = 48000;
    p->duration_secs = 4;
    p->res = 1024;
    p->n_fft = 2048;
    p->legacy = 0;
    p->gl_iters = 0;
}

/* ---------------- encode ---------------- */

int zephyr_encode(const ZephyrParams *p_in, const float *samples, size_t n, uint8_t *rgb_out)
{
    ZephyrParams p = *p_in;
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

    memset(rgb_out, 0, (size_t)p.res * p.res * 3);

    /* band data planes (mag dB norm, sin, cos) */
    float *plane = (float *)xmalloc(sizeof(float) * (size_t)feat_w * (size_t)(zone_h > 0 ? zone_h : 1));
    float *band_in = (float *)xmalloc(sizeof(float) * (size_t)bins * (size_t)frames);
    if (!plane || !band_in) { free(y); free(plane); free(band_in); spec_free(&sp); return -1; }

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
                        rgb_out[((size_t)(y0 + r) * p.res + ZY_SIDE_W + tt) * 3 + c] = (uint8_t)(v * 255.0f + 0.5f);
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
            resize2d(mg, bw, frames, dm, bh, feat_w);
            resize2d(sn, bw, frames, ds, bh, feat_w);
            resize2d(cs, bw, frames, dc, bh, feat_w);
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
                    uint8_t *px = rgb_out + ((size_t)(y0 + r) * p.res + ZY_SIDE_W + tt) * 3;
                    px[0] = (uint8_t)(clampf((db + ZY_DB_RANGE) / ZY_DB_RANGE, 0.0f, 1.0f) * 255.0f + 0.5f);
                    px[1] = (uint8_t)(clampf(s * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f);
                    px[2] = (uint8_t)(clampf(co * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f);
                }
            free(dm); free(ds); free(dc);
        }
        free(mg); free(sn); free(cs); free(dst);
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
                    uint8_t *px = rgb_out + ((size_t)(chroma_y0 + r) * p.res + ZY_SIDE_W + t) * 3;
                    px[0] = (uint8_t)(rr * 255.0f); px[1] = (uint8_t)(gg * 255.0f); px[2] = (uint8_t)(bb * 255.0f);
                }
        }
        free(chroma); free(dst);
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
                    bin = (yy - zone_y0) * bins / zone_h;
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
                    uint8_t *px = rgb_out + ((size_t)yy * p.res + xx) * 3;
                    px[0] = (uint8_t)(clampf(rr, 0, 1) * 255.0f);
                    px[1] = (uint8_t)(clampf(gg, 0, 1) * 255.0f);
                    px[2] = (uint8_t)(clampf(bb, 0, 1) * 255.0f);
                }
            }
            free(prof);
        }
    }

    /* right sidebar: original peak, uniform (decoder reads row-mean of R in first rows) */
    {
        uint8_t pv = (uint8_t)(clampf(peak, 0.0f, 1.0f) * 255.0f + 0.5f);
        for (int yy = 0; yy < p.res; ++yy)
            for (int xx = 0; xx < ZY_SIDE_W; ++xx) {
                uint8_t *px = rgb_out + ((size_t)yy * p.res + (p.res - ZY_SIDE_W + xx)) * 3;
                px[0] = pv; px[1] = pv; px[2] = pv;
            }
        /* v2: keep peak readable below header too (header overwrites top rows at left only) */
    }

    if (!p.legacy) header_write(rgb_out, p.res, &p, nb);

    free(y); free(plane); free(band_in); spec_free(&sp);
    return 0;
}

/* ---------------- decode ---------------- */

int zephyr_decode(const ZephyrParams *p_in, const uint8_t *rgb, float *samples_out)
{
    ZephyrParams p = *p_in;
    /* v2 posters are self-describing: adopt header params when present */
    int hdr_ok = header_read(rgb, p.res, &p);
    (void)hdr_ok;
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
                acc += (float)rgb[((size_t)yy * p.res + (p.res - ZY_SIDE_W + xx)) * 3];
        peak = acc / (float)(rows * ZY_SIDE_W) / 255.0f;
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
                        (float)rgb[((size_t)(y0 + r) * p.res + ZY_SIDE_W + t) * 3 + c] / 255.0f;
        }
        if (p.legacy) {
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
            /* v2 inverse of the complex-domain resize: build (mag, mag*sin, mag*cos)
               planes at image res, resize linearly, derive mag + phase. */
            for (int r = 0; r < bh; ++r)
                for (int tt = 0; tt < feat_w; ++tt) {
                    size_t ii = (size_t)r * feat_w + tt;
                    float dbn = clampf(imgp[0][ii], 0.0f, 1.0f);
                    float m = powf(10.0f, (dbn * ZY_DB_RANGE - ZY_DB_RANGE) / 20.0f);
                    float s = clampf(imgp[1][ii] * 2.0f - 1.0f, -1.0f, 1.0f);
                    float co = clampf(imgp[2][ii] * 2.0f - 1.0f, -1.0f, 1.0f);
                    imgp[0][ii] = m; imgp[1][ii] = m * s; imgp[2][ii] = m * co;
                }
            srcs[0] = imgp[0]; srcs[1] = imgp[1]; srcs[2] = imgp[2];
            dsts[0] = dec_m; dsts[1] = dec_s; dsts[2] = dec_c;
            for (int c = 0; c < 3; ++c) resize2d(srcs[c], bh, feat_w, dsts[c], bw, frames);
            for (int b = 0; b < bw; ++b)
                for (int tt = 0; tt < frames; ++tt) {
                    size_t o = (size_t)(b0 + b) * frames + tt;
                    size_t ii = (size_t)b * frames + tt;
                    float hyp = sqrtf(dec_s[ii] * dec_s[ii] + dec_c[ii] * dec_c[ii]);
                    sp.mag[o] = dec_m[ii] > 0.0f ? dec_m[ii] : 0.0f;
                    sp.sinp[o] = hyp > 1e-12f ? dec_s[ii] / hyp : 0.0f;
                    sp.cosp[o] = hyp > 1e-12f ? dec_c[ii] / hyp : 1.0f;
                }
        }
        for (int c = 0; c < 3; ++c) free(imgp[c]);
        free(dec_c); free(dec_s); free(dec_m);
    }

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
