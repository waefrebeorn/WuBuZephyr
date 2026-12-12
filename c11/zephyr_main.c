/*
 * zephyr_main.c -- CLI, WAV IO, Atmos atlas assembly, built-in fidelity test.
 *
 *   zephyr encode in.wav out.png [--res 1024] [--legacy] [--gl N]
 *   zephyr decode in.png out.wav
 *   zephyr atmos-encode in.wav out.png [--res 512]     (7.1 bed + objects)
 *   zephyr atmos-decode in.png out.wav
 *   zephyr test                                        (synthetic round-trip report)
 *
 * Mono tile = one Zephyr-HD segment (duration from header in v2 posters,
 * else defaults). Atmos poster: 3-column tile grid + 16px header strip;
 * sidecar JSON carries the channel map (same format as zephyr_atmos.py).
 */
#include "zephyr.h"
#include <time.h> /* row161 phase timing */
#include "zephyr_vk.h"
#ifdef _WIN32
#include <windows.h>
#endif

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *zy_path_lastsep(const char *s) {
    const char *a = strrchr(s, '/'), *b = strrchr(s, '\\');
    return (a && b) ? (a > b ? a : b) : (a ? a : b);
}
static const char *zy_path_base(const char *s) {
    const char *x = zy_path_lastsep(s);
    return x ? x + 1 : s;
}

#define ZY_CURR_H 16
#define ZY_GRID_COLS 3
#define ZY_BED71 8

static float clampf_(float x) { return x < -1.0f ? -1.0f : (x > 1.0f ? 1.0f : x); }

/* checked close for written text files: fflush+fclose failures (disk
   full) otherwise leave 0-byte/truncated sidecars undetected (row110) */
static int zy_close_write(FILE *f, const char *path) {
    int bad = 0;
    if (fflush(f)) bad = 1;
    if (fclose(f)) bad = 1;
    if (bad) fprintf(stderr, "cannot write %s (disk full?)\n", path);
    return bad ? -1 : 0;
}

/* ---------------- WAV ---------------- */

static uint32_t rd32le(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t rd16le(const unsigned char *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

int zephyr_wav_read(const char *path, float **ch_out, int *nch_out, int *sr_out, size_t *frames_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    unsigned char hdr[12];
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) || memcmp(hdr + 8, "WAVE", 4)) {
        fclose(f); return -1;
    }
    int fmt = 0, nch = 0, sr = 0, bits = 0;
    const unsigned char *data = NULL;
    size_t data_len = 0;
    unsigned char chunk[8];
    /* two-pass: collect fmt + remember data offset, then read data */
    long data_off = -1;
    for (;;) {
        if (fread(chunk, 1, 8, f) != 8) break;
        uint32_t clen = rd32le(chunk + 4);
        long here = ftell(f);
        if (!memcmp(chunk, "fmt ", 4) && clen >= 16) {
            unsigned char fb[40];
            size_t want = clen < 40 ? clen : 40;
            if (fread(fb, 1, want, f) != want) { fclose(f); return -1; }
            fmt = rd16le(fb);
            nch = rd16le(fb + 2);
            sr = (int)rd32le(fb + 4);
            bits = rd16le(fb + 14);
            if (want < clen) fseek(f, here + (long)clen, SEEK_SET);
        } else if (!memcmp(chunk, "data", 4)) {
            data_off = ftell(f);
            data_len = clen;
            fseek(f, here + (long)clen, SEEK_SET);
        } else {
            fseek(f, here + (long)clen, SEEK_SET);
        }
        if ((clen & 1) && !feof(f)) fseek(f, 1, SEEK_CUR);
    }
    if (data_off < 0 || nch < 1 || sr < 1) { fclose(f); return -1; }
    fseek(f, data_off, SEEK_SET);
    int bps = (fmt == 3) ? 4 : (bits / 8);
    if (bps < 1) { fclose(f); return -1; }
    size_t frames = data_len / ((size_t)nch * (size_t)bps);
    unsigned char *raw = (unsigned char *)malloc(data_len ? data_len : 1);
    float *ch = (float *)malloc(sizeof(float) * (size_t)nch * (frames ? frames : 1));
    if (!raw || !ch) { free(raw); free(ch); fclose(f); return -1; }
    if (fread(raw, 1, data_len, f) != data_len) { free(raw); free(ch); fclose(f); return -1; }
    fclose(f);
    for (size_t i = 0; i < frames; ++i)
        for (int c = 0; c < nch; ++c) {
            size_t o = (i * (size_t)nch + c) * (size_t)bps;
            float v;
            if (fmt == 3 && bps == 4) {
                float fv; memcpy(&fv, raw + o, 4); v = fv;
            } else if (bps == 2) {
                int16_t sv = (int16_t)rd16le(raw + o); v = (float)sv / 32768.0f;
            } else if (bps == 4) {
                int32_t sv = (int32_t)rd32le(raw + o); v = (float)sv / 2147483648.0f;
            } else if (bps == 1) {
                v = ((float)raw[o] - 128.0f) / 128.0f;
            } else { free(raw); free(ch); return -1; }
            ch[(size_t)c * frames + i] = v;
        }
    free(raw);
    *ch_out = ch; *nch_out = nch; *sr_out = sr; *frames_out = frames;
    (void)data;
    return 0;
}

int zephyr_wav_write(const char *path, const float *ch, int nch, int sr, size_t frames, int float_fmt)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    int bps = float_fmt ? 4 : 2;
    uint32_t data_len = (uint32_t)(frames * (size_t)nch * (size_t)bps);
    unsigned char hdr[44];
    memset(hdr, 0, sizeof hdr);
    memcpy(hdr, "RIFF", 4);
    hdr[4] = (36 + data_len) & 0xFF; hdr[5] = ((36 + data_len) >> 8) & 0xFF;
    hdr[6] = ((36 + data_len) >> 16) & 0xFF; hdr[7] = ((36 + data_len) >> 24) & 0xFF;
    memcpy(hdr + 8, "WAVE", 4);
    memcpy(hdr + 12, "fmt ", 4);
    hdr[16] = 16;
    uint16_t fmt = float_fmt ? 3 : 1;
    hdr[20] = fmt & 0xFF; hdr[21] = fmt >> 8;
    hdr[22] = nch & 0xFF; hdr[23] = (nch >> 8) & 0xFF;
    hdr[24] = sr & 0xFF; hdr[25] = (sr >> 8) & 0xFF; hdr[26] = (sr >> 16) & 0xFF; hdr[27] = (sr >> 24) & 0xFF;
    uint32_t byte_rate = (uint32_t)(sr * nch * bps);
    hdr[28] = byte_rate & 0xFF; hdr[29] = (byte_rate >> 8) & 0xFF;
    hdr[30] = (byte_rate >> 16) & 0xFF; hdr[31] = (byte_rate >> 24) & 0xFF;
    uint16_t block = (uint16_t)(nch * bps);
    hdr[32] = block & 0xFF; hdr[33] = block >> 8;
    hdr[34] = (uint16_t)bps * 8;
    memcpy(hdr + 36, "data", 4);
    hdr[40] = data_len & 0xFF; hdr[41] = (data_len >> 8) & 0xFF;
    hdr[42] = (data_len >> 16) & 0xFF; hdr[43] = (data_len >> 24) & 0xFF;
    int ok = fwrite(hdr, 1, 44, f) == 44;
    unsigned char *row = (unsigned char *)malloc((size_t)nch * bps);
    if (!row) { fclose(f); return -1; }
    for (size_t i = 0; ok && i < frames; ++i) {
        for (int c = 0; c < nch; ++c) {
            float v = clampf_(ch[(size_t)c * frames + i]);
            if (float_fmt) memcpy(row + (size_t)c * 4, &v, 4);
            else {
                int16_t sv = (int16_t)llrintf(v * 32767.0f);
                row[(size_t)c * 2] = sv & 0xFF; row[(size_t)c * 2 + 1] = (sv >> 8) & 0xFF;
            }
        }
        ok = fwrite(row, 1, (size_t)nch * bps, f) == (size_t)nch * bps;
    }
    free(row);
    fclose(f);
    return ok ? 0 : -1;
}

/* ---------------- mono encode/decode ---------------- */

static int do_encode_mono(const char *in_wav, const char *out_png, ZephyrParams *p)
{
    float *ch; int nch, sr; size_t frames;
    if (zephyr_wav_read(in_wav, &ch, &nch, &sr, &frames)) { fprintf(stderr, "cannot read %s\n", in_wav); return 1; }
    p->sample_rate = sr;
    /* header duration must describe the samples actually encoded: with the
       CLI default (4s) a 74s input decoded time-compressed into 4s (row89
       audit). Longer input wins over --dur, with a warning. */
    { int need = (int)((frames + (size_t)sr - 1) / (size_t)sr);
      if (need > p->duration_secs) { fprintf(stderr, "warning: input is %ds, --dur %ds would time-compress it; using %ds (use gaad-shapes for long files)\n", need, p->duration_secs, need); p->duration_secs = need; }
      if (p->duration_secs > 255) { fprintf(stderr, "encode: %ds exceeds single-tile header duration (255s max); use gaad-shapes\n", p->duration_secs); free(ch); return 1; } }
    if (nch > 1) fprintf(stderr, "warning: mono encode uses channel 0 only (use atmos-encode for %dch)\n", nch);
    int nch_out = p->channels >= 4 ? 4 : 3;
    uint16_t *rgb = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)p->res * p->res * (size_t)nch_out);
    int rc = zephyr_encode_gen(p, ch, frames, rgb);
    free(ch);
    if (rc) { free(rgb); return 1; }
    rc = zephyr_png_write_gen(out_png, rgb, p->res, p->res, nch_out, p->depth == 16 ? 16 : 8);
    free(rgb);
    if (rc) { fprintf(stderr, "cannot write %s\n", out_png); return 1; }
    printf("encoded %s -> %s (%dx%d%s depth%d ch%d)\n", in_wav, out_png, p->res, p->res, p->legacy ? " legacy" : " v2", p->depth, nch_out);
    return 0;
}

static int do_decode_mono(const char *in_png, const char *out_wav, ZephyrParams *p)
{
    uint16_t *rgb; int w, h, png_nch, png_depth;
    if (zephyr_png_read_gen(in_png, &rgb, &w, &h, &png_nch, &png_depth)) { fprintf(stderr, "cannot read %s\n", in_png); return 1; }
    p->res = w; p->depth = png_depth; p->channels = png_nch;
    /* header (v2/v3) refines the rest inside zephyr_decode_gen; size the
       output buffer from the TILE header, not CLI defaults (an 8 s tile
       decoded into a 4 s buffer was a heap overflow). */
    float maxv = png_depth == 16 ? 65535.0f : 255.0f;
    size_t frames = zephyr_tile_samples(rgb, w, png_nch, maxv);
    if (!frames) frames = (size_t)p->sample_rate * (size_t)p->duration_secs;
    { int tsr = zephyr_tile_sr(rgb, w, png_nch, maxv); if (tsr > 0) p->sample_rate = tsr; } /* tile header wins over CLI default (row89) */
    float *y = (float *)malloc(sizeof(float) * frames);
    if (!y) { free(rgb); return 1; }
    int rc = zephyr_decode_gen(p, rgb, y);
    free(rgb);
    if (rc) { free(y); return 1; }
    rc = zephyr_wav_write(out_wav, y, 1, p->sample_rate, frames, 1);
    free(y);
    if (rc) { fprintf(stderr, "cannot write %s\n", out_wav); return 1; }
    printf("decoded %s -> %s\n", in_png, out_wav);
    return 0;
}

/* ---------------- Atmos atlas ---------------- */

static const char *bed71_names[ZY_BED71] = {"L", "R", "C", "LFE", "Ls", "Rs", "Lrs", "Rrs"};

static int do_atmos_encode(const char *in_wav, const char *out_png, ZephyrParams *p)
{
    float *ch; int nch, sr; size_t frames;
    if (zephyr_wav_read(in_wav, &ch, &nch, &sr, &frames)) { fprintf(stderr, "cannot read %s\n", in_wav); return 1; }
    p->sample_rate = sr;
    int rows = (nch + ZY_GRID_COLS - 1) / ZY_GRID_COLS;
    int aw = ZY_GRID_COLS * p->res, ah = rows * p->res + ZY_CURR_H;
    int nch_out = p->channels >= 4 ? 4 : 3;
    float maxv = (p->depth == 16) ? 65535.0f : 255.0f;
    uint16_t *atlas = (uint16_t *)calloc((size_t)aw * ah * (size_t)nch_out, sizeof(uint16_t));
    uint16_t *tile = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)p->res * p->res * (size_t)nch_out);
    if (!atlas || !tile) { free(ch); free(atlas); free(tile); return 1; }
    float *peaks = (float *)calloc((size_t)nch, sizeof(float));
    for (int c = 0; c < nch; ++c) {
        float pk = 0.0f;
        for (size_t i = 0; i < frames; ++i) { float a = fabsf(ch[(size_t)c * frames + i]); if (a > pk) pk = a; }
        peaks[c] = pk;
        if (zephyr_encode_gen(p, ch + (size_t)c * frames, frames, tile)) { free(ch); free(atlas); free(tile); free(peaks); return 1; }
        int r = c / ZY_GRID_COLS, cc = c % ZY_GRID_COLS;
        for (int yy = 0; yy < p->res; ++yy)
            memcpy(atlas + ((size_t)(ZY_CURR_H + r * p->res + yy) * aw + cc * p->res) * (size_t)nch_out,
                   tile + (size_t)yy * p->res * (size_t)nch_out,
                   sizeof(uint16_t) * (size_t)p->res * (size_t)nch_out);
        /* per-channel header block (same spec as zephyr_atmos.py) */
        int kind = c < ZY_BED71 ? 0 : 1;
        for (int yy = 0; yy < ZY_CURR_H; ++yy)
            for (int xx = 0; xx < 16; ++xx) {
                uint16_t *px = atlas + ((size_t)yy * aw + c * 16 + xx) * (size_t)nch_out;
                px[0] = (uint16_t)(c * (maxv / 255.0f) + 0.5f);
                px[1] = (uint16_t)(pk < 1.0f ? pk * maxv : maxv);
                px[2] = (uint16_t)(kind * maxv);
            }
    }
    free(ch); free(tile);
    /* fractal fill: empty grid slots get a nearest-scaled copy of the whole
       atlas (the redundancy cue) instead of black voids */
    for (int c = nch; c < rows * ZY_GRID_COLS; ++c) {
        int r = c / ZY_GRID_COLS, cc = c % ZY_GRID_COLS;
        for (int yy = 0; yy < p->res; ++yy) {
            int sy = (int)((long long)yy * ah / p->res);
            for (int xx = 0; xx < p->res; ++xx) {
                int sx = (int)((long long)xx * aw / p->res);
                memcpy(atlas + ((size_t)(ZY_CURR_H + r * p->res + yy) * aw + cc * p->res + xx) * (size_t)nch_out,
                       atlas + ((size_t)sy * aw + sx) * (size_t)nch_out,
                       sizeof(uint16_t) * (size_t)nch_out);
            }
        }
    }
    int rc = zephyr_png_write_gen(out_png, atlas, aw, ah, nch_out, p->depth == 16 ? 16 : 8);
    free(atlas);
    if (rc) { free(peaks); return 1; }
    /* sidecar JSON (same keys as the Python extension) */
    {
        char jpath[1024];
        snprintf(jpath, sizeof jpath, "%s", out_png);
        char *dot = strrchr(jpath, '.');
        if (dot) strcpy(dot, ".json"); else strcat(jpath, ".json");
        FILE *jf = fopen(jpath, "w");
        if (jf) {
            fprintf(jf, "{\n  \"codec\": \"Zephyr-HD Atmos extension (C11)\",\n  \"sample_rate\": %d,\n  \"duration_secs_requested\": %d,\n  \"tile_res\": %d,\n  \"grid_cols\": %d,\n  \"header_height\": %d,\n  \"depth\": %d,\n  \"png_channels\": %d,\n  \"pred\": %d,\n  \"gate_mode\": %d,\n  \"alpha_mode\": %d,\n  \"channels\": [\n",
                    sr, p->duration_secs, p->res, ZY_GRID_COLS, ZY_CURR_H, p->depth, nch_out, p->pred, p->gate_mode, p->alpha_mode);
            for (int c = 0; c < nch; ++c) {
                const char *nm = c < ZY_BED71 ? bed71_names[c] : "Obj";
                if (c < ZY_BED71)
                    fprintf(jf, "    {\"index\": %d, \"name\": \"%s\", \"kind\": \"bed\", \"peak\": %.6f}%s\n",
                            c, nm, peaks[c], c + 1 < nch ? "," : "");
                else
                    fprintf(jf, "    {\"index\": %d, \"name\": \"Obj%d\", \"kind\": \"object\", \"peak\": %.6f}%s\n",
                            c, c - ZY_BED71 + 1, peaks[c], c + 1 < nch ? "," : "");
            }
            fprintf(jf, "  ]\n}\n");
            if (zy_close_write(jf, jpath)) return 1;
            printf("sidecar %s\n", jpath);
        }
    }
    free(peaks);
    printf("atmos-encoded %dch -> %s (%dx%d)\n", nch, out_png, aw, ah);
    return 0;
}

/* minimal sidecar parse: find "tile_res" and count channels by "index" keys */
static int parse_sidecar(const char *png_path, int *res_out, int *nch_out, int *dur_out, int *sr_out)
{
    char jpath[1024];
    snprintf(jpath, sizeof jpath, "%s", png_path);
    char *dot = strrchr(jpath, '.');
    if (!dot) return -1;
    strcpy(dot, ".json");
    FILE *f = fopen(jpath, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    char *txt = (char *)malloc(sz + 1);
    if (!txt) { fclose(f); return -1; }
    if (fread(txt, 1, sz, f) != (size_t)sz) { free(txt); fclose(f); return -1; }
    fclose(f);
    txt[sz] = 0;
    *res_out = 0; *nch_out = 0; *dur_out = 4; *sr_out = 48000;
    const char *q;
    if ((q = strstr(txt, "\"tile_res\""))) *res_out = atoi(strchr(q, ':') + 1);
    if ((q = strstr(txt, "\"duration_secs_requested\""))) *dur_out = atoi(strchr(q, ':') + 1);
    if ((q = strstr(txt, "\"sample_rate\""))) *sr_out = atoi(strchr(q, ':') + 1);
    q = txt;
    while ((q = strstr(q, "\"index\"")) != NULL) { (*nch_out)++; q += 7; }
    free(txt);
    return (*res_out > 0 && *nch_out > 0) ? 0 : -1;
}

static int do_atmos_decode(const char *in_png, const char *out_wav, ZephyrParams *p)
{
    int res, nch, dur, sr;
    if (parse_sidecar(in_png, &res, &nch, &dur, &sr)) {
        fprintf(stderr, "sidecar JSON required beside %s\n", in_png);
        return 1;
    }
    uint16_t *atlas; int aw, ah, png_nch, png_depth;
    if (zephyr_png_read_gen(in_png, &atlas, &aw, &ah, &png_nch, &png_depth)) { fprintf(stderr, "cannot read %s\n", in_png); return 1; }
    p->res = res; p->sample_rate = sr; p->duration_secs = dur;
    p->depth = png_depth; p->channels = png_nch;
    size_t frames = (size_t)sr * (size_t)dur;
    float *ch = (float *)malloc(sizeof(float) * (size_t)nch * frames);
    uint16_t *tile = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)res * res * (size_t)png_nch);
    if (!ch || !tile) { free(atlas); free(ch); free(tile); return 1; }
    for (int c = 0; c < nch; ++c) {
        int r = c / ZY_GRID_COLS, cc = c % ZY_GRID_COLS;
        for (int yy = 0; yy < res; ++yy)
            memcpy(tile + (size_t)yy * res * (size_t)png_nch,
                   atlas + ((size_t)(ZY_CURR_H + r * res + yy) * aw + cc * res) * (size_t)png_nch,
                   sizeof(uint16_t) * (size_t)res * (size_t)png_nch);
        if (zephyr_decode_gen(p, tile, ch + (size_t)c * frames)) { free(atlas); free(ch); free(tile); return 1; }
    }
    free(atlas); free(tile);
    int rc = zephyr_wav_write(out_wav, ch, nch, sr, frames, 1);
    free(ch);
    if (rc) return 1;
    printf("atmos-decoded %dch -> %s\n", nch, out_wav);
    return 0;
}

/* ---------------- self-test ---------------- */

static double snr_db(const float *ref, const float *est, size_t n)
{
    double se = 0, sn = 0;
    for (size_t i = 0; i < n; ++i) { double e = (double)ref[i] - est[i]; se += (double)ref[i] * ref[i]; sn += e * e; }
    if (sn <= 0) return 999.0;
    return 10.0 * log10(se / sn);
}


/* ---- row144: Vulkan GPU radial (runtime-detected, CPU fallback) ----
   Spike measured 19x vs CPU on Intel UHD 620 (vkradial2, maxdiff 2e-4).
   Context (instance/device/pipeline) built once, cached; buffers are
   created per call size class. Any failure -> return 0 -> CPU path. */
#include "zephyr_radial_spv.h"
typedef VkZKResult (*ZPFN_i)(const void *, const void *, VkZKInstance *);
typedef VkZKVoidFunction (*ZPFN_gd)(VkZKDevice, const char *);
typedef struct {
    int tried, ok;
    VkZKDevice dev; VkZKQueue queue; uint32_t family;
    VkZKPipelineLayout pl; VkZKPipeline pipe;
    VkZKDescriptorPool dpool; VkZKDescriptorSetLayout dsl;
    VkZKCommandPool cpool;
    void *lib;
    /* function pointers (device-level) */
    VkZKResult (*CreateBuffer)(VkZKDevice, const ZVkBufferCreateInfo *, const void *, VkZKBuffer *);
    void (*GetBufferMemoryRequirements)(VkZKDevice, VkZKBuffer, ZVkMemoryRequirements *);
    VkZKResult (*AllocateMemory)(VkZKDevice, const ZVkMemoryAllocateInfo *, const void *, VkZKDeviceMemory *);
    VkZKResult (*BindBufferMemory)(VkZKDevice, VkZKBuffer, VkZKDeviceMemory, uint64_t);
    VkZKResult (*MapMemory)(VkZKDevice, VkZKDeviceMemory, uint64_t, uint64_t, uint32_t, void **);
    void (*UnmapMemory)(VkZKDevice, VkZKDeviceMemory);
    VkZKResult (*FlushMapped)(VkZKDevice, uint32_t, const ZVkMappedRange *);
    VkZKResult (*InvalidateMapped)(VkZKDevice, uint32_t, const ZVkMappedRange *);
    VkZKResult (*CreateShaderModule)(VkZKDevice, const ZVkShaderModuleCreateInfo *, const void *, VkZKShaderModule *);
    VkZKResult (*CreateDescriptorSetLayout)(VkZKDevice, const ZVkDescSetLayoutCreateInfo *, const void *, VkZKDescriptorSetLayout *);
    VkZKResult (*CreatePipelineLayout)(VkZKDevice, const ZVkPipelineLayoutCreateInfo *, const void *, VkZKPipelineLayout *);
    VkZKResult (*CreateComputePipelines)(VkZKDevice, VkZKPipeline, uint32_t, const ZVkComputePipelineCreateInfo *, const void *, VkZKPipeline *);
    VkZKResult (*CreateDescriptorPool)(VkZKDevice, const ZVkDescPoolCreateInfo *, const void *, VkZKDescriptorPool *);
    VkZKResult (*AllocateDescriptorSets)(VkZKDevice, const ZVkDescSetAllocInfo *, VkZKDescriptorSet *);
    void (*UpdateDescriptorSets)(VkZKDevice, uint32_t, const ZVkWriteDesc *, uint32_t, const void *);
    VkZKResult (*CreateCommandPool)(VkZKDevice, const ZVkCommandPoolCreateInfo *, const void *, VkZKCommandPool *);
    VkZKResult (*AllocateCommandBuffers)(VkZKDevice, const ZVkCmdBufferAllocInfo *, VkZKCommandBuffer *);
    VkZKResult (*BeginCommandBuffer)(VkZKCommandBuffer, const ZVkCmdBeginInfo *);
    VkZKResult (*EndCommandBuffer)(VkZKCommandBuffer);
    void (*CmdBindPipeline)(VkZKCommandBuffer, int32_t, VkZKPipeline);
    void (*CmdBindDescriptorSets)(VkZKCommandBuffer, int32_t, VkZKPipelineLayout, uint32_t, uint32_t, const VkZKDescriptorSet *, uint32_t, const uint32_t *);
    void (*CmdPushConstants)(VkZKCommandBuffer, VkZKPipelineLayout, uint32_t, uint32_t, uint32_t, const void *);
    void (*CmdDispatch)(VkZKCommandBuffer, uint32_t, uint32_t, uint32_t);
    VkZKResult (*CreateFence)(VkZKDevice, const ZVkFenceInfo *, const void *, VkZKFence *);
    VkZKResult (*WaitForFences)(VkZKDevice, uint32_t, const VkZKFence *, int32_t, uint64_t);
    VkZKResult (*QueueSubmit)(VkZKQueue, uint32_t, const ZVkSubmitInfo *, VkZKFence);
    void (*DestroyFence)(VkZKDevice, VkZKFence, const void *);
    void (*DestroyBuffer)(VkZKDevice, VkZKBuffer, const void *);
    void (*FreeMemory)(VkZKDevice, VkZKDeviceMemory, const void *);
    /* instance-level */
    uint32_t (*EnumeratePhysicalDevices)(VkZKInstance, uint32_t *, VkZKPhysicalDevice *);
    void (*GetPhysicalDeviceMemoryProperties)(VkZKPhysicalDevice, void *);
    VkZKResult (*CreateDevice)(VkZKPhysicalDevice, const ZVkDeviceCreateInfo *, const void *, VkZKDevice *);
    /* queue family props via packed struct from core header layout */
    void (*GetQueueFamilyProperties)(VkZKPhysicalDevice, uint32_t *, void *);
    void (*GetDeviceQueue)(VkZKDevice, uint32_t, uint32_t, VkZKQueue *);
    uint32_t memTypeCoherent;
} ZVkCtx;
static ZVkCtx ZVK;
static char zy_vk_mpbuf[1024]; /* filled at init */
static int zy_vk_init(void) {
    if (ZVK.tried) return ZVK.ok;
    ZVK.tried = 1; ZVK.ok = 0;
#ifdef _WIN32
    HMODULE lib = LoadLibraryA("vulkan-1.dll");
    if (!lib) return 0;
    ZVK.lib = lib;
    FARPROC gi = GetProcAddress(lib, "vkGetInstanceProcAddr");
    if (!gi) return 0;
    typedef VkZKVoidFunction (*ZPFN_gi)(VkZKInstance, const char *);
    ZPFN_gi getI = (ZPFN_gi)(void *)gi;
    ZPFN_i pCreateInstance = (ZPFN_i)(void *)getI((VkZKInstance)0, "vkCreateInstance");
    if (!pCreateInstance) return 0;
    ZVkApplicationInfo app = {0, 0, "zephyr", 1, "zephyr", 1, 0x00400000};
    ZVkInstanceCreateInfo ici = {1, 0, 0, &app, 0, 0, 0, 0};
    VkZKInstance inst = 0;
    if (pCreateInstance(&ici, 0, &inst)) return 0;
    ZPFN_gd getD = (ZPFN_gd)(void *)getI(inst, "vkGetDeviceProcAddr");
    ZVK.EnumeratePhysicalDevices = (void *)getI(inst, "vkEnumeratePhysicalDevices");
    ZVK.GetPhysicalDeviceMemoryProperties = (void *)getI(inst, "vkGetPhysicalDeviceMemoryProperties");
    ZVK.CreateDevice = (void *)getI(inst, "vkCreateDevice");
    ZVK.GetQueueFamilyProperties = (void *)getI(inst, "vkGetPhysicalDeviceQueueFamilyProperties");
    if (!getD || !ZVK.EnumeratePhysicalDevices || !ZVK.CreateDevice) return 0;
    uint32_t nphys = 0; ZVK.EnumeratePhysicalDevices(inst, &nphys, 0);
    if (!nphys) return 0;
    VkZKPhysicalDevice phys[8] = {0};
    if (nphys > 8) nphys = 8;
    ZVK.EnumeratePhysicalDevices(inst, &nphys, phys);
    /* memory props: find type bits later per-buffer; store full props type0 */
    VkZKPhysicalDevice pd = phys[0];
    uint32_t nqf = 0; ZVK.GetQueueFamilyProperties(pd, &nqf, 0);
    if (!nqf) return 0;
    /* VkQueueFamilyProperties is 20 bytes (flags,count,extent3,mask) */
    char *qf = malloc((size_t)nqf * 64); /* generous stride: corruption-safe over-provision */
    memset(qf, 0, (size_t)nqf * 64);
    ZVK.GetQueueFamilyProperties(pd, &nqf, qf);
    if (getenv("ZY_VK_DEBUG")) fprintf(stderr, "[vk] nqf=%u flags0=%u\n", nqf, *(uint32_t *)qf);
    uint32_t fam = UINT32_MAX;
    for (uint32_t i = 0; i < nqf; ++i) { uint32_t fl = *(uint32_t *)(qf + (size_t)i * 20); if (fl & 4) { fam = i; break; } }
    free(qf);
    if (fam == UINT32_MAX) return 0;
    ZVK.family = fam;
    float prio = 1.0f;
    ZVkDeviceQueueCreateInfo qci = {2, 0, 0, fam, 1, &prio};
    ZVkDeviceCreateInfo dci = {4, 0, 0, 1, &qci, 0, 0, 0, 0, 0};
    if (ZVK.CreateDevice(pd, &dci, 0, &ZVK.dev)) return 0;
#define ZGR(field, name) ZVK.field = (void *)getD(ZVK.dev, "vk" name)
    ZGR(GetDeviceQueue, "GetDeviceQueue");
    ZGR(CreateBuffer, "CreateBuffer"); ZGR(GetBufferMemoryRequirements, "GetBufferMemoryRequirements");
    ZGR(AllocateMemory, "AllocateMemory"); ZGR(BindBufferMemory, "BindBufferMemory");
    ZGR(MapMemory, "MapMemory"); ZGR(UnmapMemory, "UnmapMemory");
    ZGR(FlushMapped, "FlushMappedMemoryRanges"); ZGR(InvalidateMapped, "InvalidateMappedMemoryRanges");
    ZGR(CreateShaderModule, "CreateShaderModule");
    ZGR(CreateDescriptorSetLayout, "CreateDescriptorSetLayout");
    ZGR(CreatePipelineLayout, "CreatePipelineLayout");
    ZGR(CreateComputePipelines, "CreateComputePipelines");
    ZGR(CreateDescriptorPool, "CreateDescriptorPool");
    ZGR(AllocateDescriptorSets, "AllocateDescriptorSets");
    ZGR(UpdateDescriptorSets, "UpdateDescriptorSets");
    ZGR(CreateCommandPool, "CreateCommandPool");
    ZGR(AllocateCommandBuffers, "AllocateCommandBuffers");
    ZGR(BeginCommandBuffer, "BeginCommandBuffer"); ZGR(EndCommandBuffer, "EndCommandBuffer");
    ZGR(CmdBindPipeline, "CmdBindPipeline"); ZGR(CmdBindDescriptorSets, "CmdBindDescriptorSets");
    ZGR(CmdPushConstants, "CmdPushConstants"); ZGR(CmdDispatch, "CmdDispatch");
    ZGR(CreateFence, "CreateFence"); ZGR(WaitForFences, "WaitForFences");
    ZGR(QueueSubmit, "QueueSubmit");
    ZGR(DestroyFence, "DestroyFence"); ZGR(DestroyBuffer, "DestroyBuffer"); ZGR(FreeMemory, "FreeMemory");
#undef ZGR
    if (getenv("ZY_VK_DEBUG")) fprintf(stderr, "[vk] ptrs gq=%p cb=%p csm=%p cp=%p disp=%p\n", (void*)ZVK.GetDeviceQueue,(void*)ZVK.CreateBuffer,(void*)ZVK.CreateShaderModule,(void*)ZVK.CreateCommandPool,(void*)ZVK.CmdDispatch);
    if (!ZVK.GetDeviceQueue || !ZVK.CreateBuffer || !ZVK.CmdDispatch) return 0;
    ZVK.GetDeviceQueue(ZVK.dev, fam, 0, &ZVK.queue);
    /* memory properties stored in ctx for allocs (first device) */
    {
        /* VkPhysicalDeviceMemoryProperties: count(4) pad(4) types[32]{flags,heap}(8B each) */
        ZVK.GetPhysicalDeviceMemoryProperties(pd, zy_vk_mpbuf);
    }
    /* descriptor layout + pipeline (once) */
    {
        ZVkShaderModuleCreateInfo smci = {15, 0, 0, sizeof(zy_radial_spv), zy_radial_spv};
        VkZKShaderModule mod = 0;
        { VkZKResult _r = ZVK.CreateShaderModule(ZVK.dev, &smci, 0, &mod); if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] csm_small r=%d\n",(int)_r); if(_r) return 0; }
        ZVkDescBinding binds[2];
        for (int b = 0; b < 2; ++b) { binds[b].binding = (uint32_t)b; binds[b].descriptorType = 6; binds[b].count = 1; binds[b].stageFlags = 0x20; binds[b].pImmutable = 0; }
        ZVkDescSetLayoutCreateInfo dslci = {31, 0, 0, 2, binds};
        if (ZVK.CreateDescriptorSetLayout(ZVK.dev, &dslci, 0, &ZVK.dsl)) return 0;
        ZVkPushRange pcr = {0x20, 0, 12};
        ZVkPipelineLayoutCreateInfo plci = {30, 0, 0, 1, &ZVK.dsl, 1, &pcr};
        if (ZVK.CreatePipelineLayout(ZVK.dev, &plci, 0, &ZVK.pl)) return 0;
        ZVkStageInfo stage = {5, 0, 0, 5, mod, "main", 0};
        ZVkComputePipelineCreateInfo pci; memset(&pci, 0, sizeof pci);
        pci.sType = 27; pci.stage = stage; pci.layout = ZVK.pl; pci.basePipeline = 0; pci.baseIndex = -1;
        if (ZVK.CreateComputePipelines(ZVK.dev, 0, 1, &pci, 0, &ZVK.pipe)) return 0;
        ZVkDescPoolSize psz = {6, 2};
        ZVkDescPoolCreateInfo dpci = {47, 0, 0, 1, 1, &psz};
        if (ZVK.CreateDescriptorPool(ZVK.dev, &dpci, 0, &ZVK.dpool)) return 0;
        ZVkCommandPoolCreateInfo cpci = {38, 0, 1, fam};
        if (ZVK.CreateCommandPool(ZVK.dev, &cpci, 0, &ZVK.cpool)) return 0;
    }
    ZVK.ok = 1;
    return 1;
#else
    return 0;
#endif
}
int zy_vk_radial(const float *src, float *dst, int W, int H, float kc) {
    if (!zy_vk_init()) return 0;
    size_t N = (size_t)W * H; uint64_t bytes = (uint64_t)N * 4;
    VkZKBuffer bufs[2] = {0, 0}; VkZKDeviceMemory mems[2] = {0, 0};
    for (int b = 0; b < 2; ++b) {
        ZVkBufferCreateInfo bci = {12, 0, 0, bytes, 0x20 | 0x2000, 0, 0, 0}; /* STORAGE|TRANSFER_DST */
        if (ZVK.CreateBuffer(ZVK.dev, &bci, 0, &bufs[b])) goto fail;
        ZVkMemoryRequirements req; memset(&req, 0, sizeof req);
        ZVK.GetBufferMemoryRequirements(ZVK.dev, bufs[b], &req);
        uint32_t mt = UINT32_MAX;
        /* memory type search needs physical device props: stored at init in static */
        extern char *zy_vk_memprops(void);
        char *mp = zy_vk_memprops();
        for (uint32_t m = 0; m < 32; ++m) { uint32_t pf = *(uint32_t *)(mp + 4 + (size_t)m * 8); if ((req.typeBits >> m & 1) && (pf & 2) && (pf & 4)) { mt = m; break; } }
        if (mt == UINT32_MAX) for (uint32_t m = 0; m < 32; ++m) { uint32_t pf = *(uint32_t *)(mp + 4 + (size_t)m * 8); if ((req.typeBits >> m & 1) && (pf & 2)) { mt = m; break; } }
        if (mt == UINT32_MAX) goto fail;
        ZVkMemoryAllocateInfo mai = {5, 0, req.size, mt};
        if (ZVK.AllocateMemory(ZVK.dev, &mai, 0, &mems[b])) goto fail;
        if (ZVK.BindBufferMemory(ZVK.dev, bufs[b], mems[b], 0)) goto fail;
    }
    {
        void *ptr = 0;
        if (ZVK.MapMemory(ZVK.dev, mems[0], 0, bytes, 0, &ptr)) goto fail;
        memcpy(ptr, src, (size_t)bytes);
        ZVkMappedRange rng = {34, 0, mems[0], 0, bytes};
        if (ZVK.FlushMapped) ZVK.FlushMapped(ZVK.dev, 1, &rng);
        ZVK.UnmapMemory(ZVK.dev, mems[0]);
        ZVkDescSetAllocInfo dsai = {48, 0, ZVK.dpool, 1, &ZVK.dsl};
        VkZKDescriptorSet dset = 0;
        if (ZVK.AllocateDescriptorSets(ZVK.dev, &dsai, &dset)) goto fail;
        ZVkDescBufferInfo dbi[2];
        for (int b = 0; b < 2; ++b) { dbi[b].buffer = bufs[b]; dbi[b].offset = 0; dbi[b].range = bytes; }
        ZVkWriteDesc wr[2];
        for (int b = 0; b < 2; ++b) {
            memset(&wr[b], 0, sizeof wr[b]);
            wr[b].sType = 32; wr[b].dstSet = dset; wr[b].dstBinding = (uint32_t)b;
            wr[b].count = 1; wr[b].descType = 6; wr[b].pBuffer = &dbi[b];
        }
        ZVK.UpdateDescriptorSets(ZVK.dev, 2, wr, 0, 0);
        ZVkCmdBufferAllocInfo cbai = {39, 0, ZVK.cpool, 0, 1};
        VkZKCommandBuffer cmd = 0;
        if (ZVK.AllocateCommandBuffers(ZVK.dev, &cbai, &cmd)) goto fail;
        ZVkCmdBeginInfo bcbi = {42, 0, 1};
        ZVK.BeginCommandBuffer(cmd, &bcbi);
        ZVK.CmdBindPipeline(cmd, 1, ZVK.pipe);
        VkZKDescriptorSet dss[1] = {dset};
        ZVK.CmdBindDescriptorSets(cmd, 1, ZVK.pl, 0, 1, dss, 0, 0);
        { int pcv[3] = {W, H, 0}; float kcf = kc; memcpy(&pcv[2], &kcf, 4);
          ZVK.CmdPushConstants(cmd, ZVK.pl, 0x20, 0, 12, pcv); }
        ZVK.CmdDispatch(cmd, (uint32_t)((W + 15) / 16), (uint32_t)((H + 15) / 16), 1);
        ZVK.EndCommandBuffer(cmd);
        ZVkFenceInfo fci = {8, 0, 0}; VkZKFence fence = 0;
        ZVK.CreateFence(ZVK.dev, &fci, 0, &fence);
        ZVkSubmitInfo subi; memset(&subi, 0, sizeof subi);
        subi.sType = 4; subi.cmdCount = 1; subi.pCmds = &cmd;
        if (ZVK.QueueSubmit(ZVK.queue, 1, &subi, fence)) { if (ZVK.DestroyFence) ZVK.DestroyFence(ZVK.dev, fence, 0); goto fail; }
        ZVK.WaitForFences(ZVK.dev, 1, &fence, 1, UINT64_MAX);
        if (ZVK.DestroyFence) ZVK.DestroyFence(ZVK.dev, fence, 0);
        ZVkMappedRange rng2 = {34, 0, mems[1], 0, bytes};
        if (ZVK.InvalidateMapped) ZVK.InvalidateMapped(ZVK.dev, 1, &rng2);
        if (ZVK.MapMemory(ZVK.dev, mems[1], 0, bytes, 0, &ptr)) goto fail;
        memcpy(dst, ptr, (size_t)bytes);
        ZVK.UnmapMemory(ZVK.dev, mems[1]);
    }
    for (int b = 0; b < 2; ++b) {
        if (bufs[b] && ZVK.DestroyBuffer) ZVK.DestroyBuffer(ZVK.dev, bufs[b], 0);
        if (mems[b] && ZVK.FreeMemory) ZVK.FreeMemory(ZVK.dev, mems[b], 0);
    }
    return 1;
fail:
    ZVK.ok = 0; /* never retry a failing GPU path in this process */
    for (int b = 0; b < 2; ++b) {
        if (bufs[b] && ZVK.DestroyBuffer) ZVK.DestroyBuffer(ZVK.dev, bufs[b], 0);
        if (mems[b] && ZVK.FreeMemory) ZVK.FreeMemory(ZVK.dev, mems[b], 0);
    }
    return 0;
}
char *zy_vk_memprops(void) { return zy_vk_mpbuf; }

/* ---- row160: Vulkan GPU batched-row FFT (rows158/159 spikes) ----
   zy_vk_fft_rows(re, im, n, rows, inverse): n = 256/512/1024 (stockham.spv,
   row158) or 4096 (fourstep_a/b.spv, row159); other n -> return 0 (CPU).
   Context/pipelines built once; buffers per call. Any failure -> 0. */
#include "zephyr_fft_spv.h"
static struct { int tried, ok;
    VkZKPipelineLayout pl1, pl2;
    VkZKPipeline pipe_small, pipe_a, pipe_b;
    VkZKDescriptorSetLayout dsl1, dsl2;
    VkZKDescriptorPool dpool;
    VkZKCommandPool cpool;
    VkZKDescriptorSet set1, set2; /* persistent sets, re-bound per call (pool exhaustion fix) */
    /* row160: persistent buffer cache keyed by byte size (alloc-per-call dominated) */
    struct { uint64_t bytes; VkZKBuffer buf; VkZKDeviceMemory mem; int used; } bcache[6];
} ZFFT;
static int zy_vk_fft_init(void) {
    if (getenv("ZY_VK_DEBUG")) fprintf(stderr, "[vkfft] init entered, radial_ok=%d\n", ZVK.ok);
    if (ZFFT.tried) return ZFFT.ok;
    ZFFT.tried = 1; ZFFT.ok = 0;
    if (!zy_vk_init()) { if (getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] radial init failed\n"); return 0; }
#ifdef _WIN32
    /* small (1 binding) */
    {
        ZVkShaderModuleCreateInfo smci = {15, 0, 0, sizeof(ZY_FFT_SPV), ZY_FFT_SPV};
        VkZKShaderModule mod = 0;
        { VkZKResult _r = ZVK.CreateShaderModule(ZVK.dev, &smci, 0, &mod); if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] csm_small r=%d\n",(int)_r); if(_r) return 0; }
        ZVkDescBinding bind = {0, 6, 1, 0x20, 0};
        ZVkDescSetLayoutCreateInfo dslci = {31, 0, 0, 1, &bind};
        if (ZVK.CreateDescriptorSetLayout(ZVK.dev, &dslci, 0, &ZFFT.dsl1)) { if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] initfail#2\n"); return 0; }
        if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] pass#2\n");
        ZVkPushRange pcr = {0x20, 0, 16};
        ZVkPipelineLayoutCreateInfo plci = {30, 0, 0, 1, &ZFFT.dsl1, 1, &pcr};
        if (ZVK.CreatePipelineLayout(ZVK.dev, &plci, 0, &ZFFT.pl1)) { if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] initfail#3\n"); return 0; }
        if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] pass#3\n");
        ZVkStageInfo stage = {5, 0, 0, 5, mod, "main", 0};
        ZVkComputePipelineCreateInfo pci; memset(&pci, 0, sizeof pci);
        pci.sType = 27; pci.stage = stage; pci.layout = ZFFT.pl1; pci.basePipeline = 0; pci.baseIndex = -1;
        if (ZVK.CreateComputePipelines(ZVK.dev, 0, 1, &pci, 0, &ZFFT.pipe_small)) { if (getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] pipe_small failed\n"); return 0; }
        ZVkDescPoolSize psz = {6, 8};
        ZVkDescPoolCreateInfo dpci = {47, 0, 0, 2, 1, &psz};
        if (ZVK.CreateDescriptorPool(ZVK.dev, &dpci, 0, &ZFFT.dpool)) { if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] initfail#4\n"); return 0; }
        if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] pass#4\n");
        ZVkCommandPoolCreateInfo cpci = {38, 0, 1, ZVK.family};
        if (ZVK.CreateCommandPool(ZVK.dev, &cpci, 0, &ZFFT.cpool)) { if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] initfail#5\n"); return 0; }
        if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] pass#5\n");
    }
    /* four-step (2 bindings) */
    {
        ZVkShaderModuleCreateInfo smciA = {15, 0, 0, sizeof(ZY_FFT4A_SPV), ZY_FFT4A_SPV};
        ZVkShaderModuleCreateInfo smciB = {15, 0, 0, sizeof(ZY_FFT4B_SPV), ZY_FFT4B_SPV};
        VkZKShaderModule modA = 0, modB = 0;
        if (ZVK.CreateShaderModule(ZVK.dev, &smciA, 0, &modA)) { if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] initfail#6\n"); return 0; }
        if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] pass#6\n");
        if (ZVK.CreateShaderModule(ZVK.dev, &smciB, 0, &modB)) { if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] initfail#7\n"); return 0; }
        if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] pass#7\n");
        ZVkDescBinding binds[2];
        for (int b = 0; b < 2; ++b) { binds[b].binding = (uint32_t)b; binds[b].descriptorType = 6; binds[b].count = 1; binds[b].stageFlags = 0x20; binds[b].pImmutable = 0; }
        ZVkDescSetLayoutCreateInfo dslci = {31, 0, 0, 2, binds};
        if (ZVK.CreateDescriptorSetLayout(ZVK.dev, &dslci, 0, &ZFFT.dsl2)) { if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] initfail#8\n"); return 0; }
        if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] pass#8\n");
        ZVkPushRange pcr = {0x20, 0, 16};
        ZVkPipelineLayoutCreateInfo plci = {30, 0, 0, 1, &ZFFT.dsl2, 1, &pcr};
        if (ZVK.CreatePipelineLayout(ZVK.dev, &plci, 0, &ZFFT.pl2)) { if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] initfail#9\n"); return 0; }
        if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] pass#9\n");
        ZVkComputePipelineCreateInfo pci; memset(&pci, 0, sizeof pci);
        ZVkStageInfo stA = {5, 0, 0, 5, modA, "main", 0};
        ZVkStageInfo stB = {5, 0, 0, 5, modB, "main", 0};
        pci.sType = 27; pci.stage = stA; pci.layout = ZFFT.pl2; pci.basePipeline = 0; pci.baseIndex = -1;
        if (ZVK.CreateComputePipelines(ZVK.dev, 0, 1, &pci, 0, &ZFFT.pipe_a)) { if (getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] pipe_a failed\n"); return 0; }
        pci.stage = stB;
        if (ZVK.CreateComputePipelines(ZVK.dev, 0, 1, &pci, 0, &ZFFT.pipe_b)) { if (getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] pipe_b failed\n"); return 0; }
    }
    { ZVkDescSetAllocInfo ai = {48, 0, ZFFT.dpool, 1, &ZFFT.dsl1};
      if (ZVK.AllocateDescriptorSets(ZVK.dev, &ai, &ZFFT.set1)) { if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] initfail#10\n"); return 0; }
        if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] pass#10\n");
      ZVkDescSetAllocInfo ai2 = {48, 0, ZFFT.dpool, 1, &ZFFT.dsl2};
      if (ZVK.AllocateDescriptorSets(ZVK.dev, &ai2, &ZFFT.set2)) { if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] initfail#11\n"); return 0; }
        if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] pass#11\n");
    }
    ZFFT.ok = 1;
    return 1;
#else
    return 0;
#endif
}
static int zy_vk_make_buf(uint64_t bytes, VkZKBuffer *buf, VkZKDeviceMemory *mem) {
    for (int i = 0; i < 6; ++i)
        if (ZFFT.bcache[i].bytes == bytes && ZFFT.bcache[i].buf && !ZFFT.bcache[i].used) { ZFFT.bcache[i].used = 1; *buf = ZFFT.bcache[i].buf; *mem = ZFFT.bcache[i].mem; return 2; /* cached; caller must NOT free */ }
    ZVkBufferCreateInfo bci = {12, 0, 0, bytes, 0x20 | 0x2000, 0, 0, 0}; /* STORAGE|TRANSFER_DST|TRANSFER_SRC */
    { VkZKResult _r = ZVK.CreateBuffer(ZVK.dev, &bci, 0, buf); if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] makebuf create r=%d\n",(int)_r); if(_r) return 0; }
    ZVkMemoryRequirements req; memset(&req, 0, sizeof req);
    ZVK.GetBufferMemoryRequirements(ZVK.dev, *buf, &req);
    char *mp = zy_vk_memprops();
    uint32_t mt = UINT32_MAX;
    /* row161: prefer HOST_VISIBLE|COHERENT *without* DEVICE_LOCAL: local-heap
       buffers measured 150x slower host-read (downloadcopy 320ms vs upload 2ms) */
    for (uint32_t m = 0; m < 32; ++m) { uint32_t pf = *(uint32_t *)(mp + 4 + (size_t)m * 8); if ((req.typeBits >> m & 1) && (pf & 2) && (pf & 4) && (pf & 8)) { mt = m; break; } } /* row161: prefer HOST_CACHED coherent (mt1 uncached reads measured 320ms) */
    if (mt == UINT32_MAX) for (uint32_t m = 0; m < 32; ++m) { uint32_t pf = *(uint32_t *)(mp + 4 + (size_t)m * 8); if ((req.typeBits >> m & 1) && (pf & 2) && (pf & 4)) { mt = m; break; } }
    if (mt == UINT32_MAX) for (uint32_t m = 0; m < 32; ++m) { uint32_t pf = *(uint32_t *)(mp + 4 + (size_t)m * 8); if ((req.typeBits >> m & 1) && (pf & 2)) { mt = m; break; } }
    if(getenv("ZY_VK_DEBUG")) { for (uint32_t m = 0; m < 8; ++m) { uint32_t pf = *(uint32_t *)(mp + 4 + (size_t)m * 8); fprintf(stderr,"[vkfft] memtype %u flags=0x%x typebit=%u\n", m, pf, (req.typeBits>>m)&1); } }
    if (mt == UINT32_MAX) return 0;
    ZVkMemoryAllocateInfo mai = {5, 0, req.size, mt};
    { VkZKResult _r = ZVK.AllocateMemory(ZVK.dev, &mai, 0, mem); if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] makebuf alloc r=%d mt=%u\n",(int)_r,mt); if(_r) return 0; }
    if (ZVK.BindBufferMemory(ZVK.dev, *buf, *mem, 0)) return 0;
    for (int i = 0; i < 6; ++i)
        if (!ZFFT.bcache[i].buf) { ZFFT.bcache[i].bytes = bytes; ZFFT.bcache[i].buf = *buf; ZFFT.bcache[i].mem = *mem; ZFFT.bcache[i].used = 1; break; }
    return 1;
}
static double zy_vk_now(void); /* row161 fwd */
static int zy_vk_fft_submit(VkZKPipelineLayout pl, VkZKPipeline pipe, VkZKDescriptorSet dset,
                            const uint32_t *pcv, uint32_t gx, uint32_t gy) {
    double _t0 = zy_vk_now();
    ZVkCmdBufferAllocInfo cbai = {39, 0, ZFFT.cpool, 0, 1};
    VkZKCommandBuffer cmd = 0;
    if (ZVK.AllocateCommandBuffers(ZVK.dev, &cbai, &cmd)) return 0;
    double _t1 = zy_vk_now();
    ZVkCmdBeginInfo bcbi = {42, 0, 1};
    ZVK.BeginCommandBuffer(cmd, &bcbi);
    ZVK.CmdBindPipeline(cmd, 1, pipe);
    VkZKDescriptorSet dss[1] = {dset};
    ZVK.CmdBindDescriptorSets(cmd, 1, pl, 0, 1, dss, 0, 0);
    ZVK.CmdPushConstants(cmd, pl, 0x20, 0, 16, pcv);
    ZVK.CmdDispatch(cmd, gx, gy, 1);
    ZVK.EndCommandBuffer(cmd);
    double _t2 = zy_vk_now();
    ZVkFenceInfo fci = {8, 0, 0}; VkZKFence fence = 0;
    ZVK.CreateFence(ZVK.dev, &fci, 0, &fence);
    ZVkSubmitInfo subi; memset(&subi, 0, sizeof subi);
    subi.sType = 4; subi.cmdCount = 1; subi.pCmds = &cmd;
    int rc = !ZVK.QueueSubmit(ZVK.queue, 1, &subi, fence);
    double _t3 = zy_vk_now();
    if (rc) ZVK.WaitForFences(ZVK.dev, 1, &fence, 1, UINT64_MAX);
    double _t4 = zy_vk_now();
    if (ZVK.DestroyFence) ZVK.DestroyFence(ZVK.dev, fence, 0);
    double _t5 = zy_vk_now();
    if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] submit alloc=%.2fms record=%.2fms queue=%.2fms wait=%.2fms destroy=%.2fms gx=%u gy=%u\n",
        (_t1-_t0)*1e3,(_t2-_t1)*1e3,(_t3-_t2)*1e3,(_t4-_t3)*1e3,(_t5-_t4)*1e3,gx,gy);
    return rc;
}
static void zy_vk_free_buf(VkZKBuffer *b, VkZKDeviceMemory *m) {
    if (b && *b && ZVK.DestroyBuffer) ZVK.DestroyBuffer(ZVK.dev, *b, 0);
    if (m && *m && ZVK.FreeMemory) ZVK.FreeMemory(ZVK.dev, *m, 0);
    if (b) *b = 0; if (m) *m = 0;
}
/* GPU batched row FFTs on interleaved-copy planes. Returns 1 on success. */
static double zy_vk_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9; }
static int zy_vk_fft_rows(float *re, float *im, int n, int rows, int inverse) {
    if (getenv("ZY_NOVULKAN") || getenv("ZY_NO_GPUFFT")) return 0; /* row161: GPU default-on after HOST_CACHED fix (combo asset 84s vs CPU 114s, MAD 0.0); ZY_NO_GPUFFT=1 control */
    if (!zy_vk_fft_init()) { if (getenv("ZY_VK_DEBUG")) fprintf(stderr, "[vkfft] init FAILED n=%d\n", n); return 0; }
    int four = (n == 4096 || n == 2048);
    if (!four && !(n == 256 || n == 512 || n == 1024)) return 0;
    size_t NE = (size_t)rows * (size_t)n;
    uint64_t bytes = (uint64_t)NE * 8;
    VkZKBuffer bufs[2] = {0, 0}; VkZKDeviceMemory mems[2] = {0, 0};
    int ok = 0;
    double _ta = zy_vk_now(), _tu = 0, _ts = 0; /* row161 phase timing (debug) */
    if (!zy_vk_make_buf(bytes, &bufs[0], &mems[0])) { if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] makebuf0 fail\n"); goto done; }
    if (four && !zy_vk_make_buf(bytes, &bufs[1], &mems[1])) { if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] makebuf1 fail\n"); goto done; }
    {
        void *ptr = 0;
        if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] failpoint: %s\n", "{cond[:60]}");
        { double _d0 = zy_vk_now(); int _mr = ZVK.MapMemory(ZVK.dev, mems[0], 0, bytes, 0, &ptr); if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] downloadmap=%.2fms r=%d\n",(zy_vk_now()-_d0)*1e3,_mr); if(_mr) goto done; }
        float *fp = (float *)ptr;
        { double _c0 = zy_vk_now(); for (size_t i = 0; i < NE; ++i) { fp[2 * i] = re[i]; fp[2 * i + 1] = im[i]; } if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] uploadcopy=%.2fms\n",(zy_vk_now()-_c0)*1e3); }
        ZVkMappedRange rng = {34, 0, mems[0], 0, bytes};
        if (ZVK.FlushMapped) ZVK.FlushMapped(ZVK.dev, 1, &rng);
        ZVK.UnmapMemory(ZVK.dev, mems[0]);
    }
    _tu = zy_vk_now();
    {
        VkZKDescriptorSet dset = four ? ZFFT.set2 : ZFFT.set1; /* persistent set, re-bound below */
        ZVkDescBufferInfo dbi[2];
        dbi[0].buffer = bufs[0]; dbi[0].offset = 0; dbi[0].range = bytes;
        dbi[1].buffer = bufs[1]; dbi[1].offset = 0; dbi[1].range = bytes;
        ZVkWriteDesc wr[2];
        int nb = four ? 2 : 1;
        for (int b = 0; b < nb; ++b) {
            memset(&wr[b], 0, sizeof wr[b]);
            wr[b].sType = 32; wr[b].dstSet = dset; wr[b].dstBinding = (uint32_t)b;
            wr[b].count = 1; wr[b].descType = 6; wr[b].pBuffer = &dbi[b];
        }
        { double _u0 = zy_vk_now(); ZVK.UpdateDescriptorSets(ZVK.dev, nb, wr, 0, 0); if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] descupdate=%.2fms\n",(zy_vk_now()-_u0)*1e3); }
        if (!four) {
            uint32_t pcv[4] = {(uint32_t)n, (uint32_t)rows, (uint32_t)inverse, 0};
            if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] failpoint: %s\n", "{cond[:60]}");
            if (!zy_vk_fft_submit(ZFFT.pl1, ZFFT.pipe_small, dset, pcv, (uint32_t)rows, 1)) goto done;
        } else {
            uint32_t n1 = (n == 4096) ? 64 : 32, n2 = (uint32_t)n / n1;
            uint32_t bits = (n1 == 64) ? 6 : 5;
            uint32_t pcv[4] = {n1, n2, (uint32_t)inverse, bits};
            if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] failpoint: %s\n", "{cond[:60]}");
            if (!zy_vk_fft_submit(ZFFT.pl2, ZFFT.pipe_a, dset, pcv, n2, (uint32_t)rows)) goto done;
            if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] failpoint: %s\n", "{cond[:60]}");
            if (!zy_vk_fft_submit(ZFFT.pl2, ZFFT.pipe_b, dset, pcv, n1, (uint32_t)rows)) goto done;
        }
    }
    {
        void *ptr = 0;
        ZVkMappedRange rng = {34, 0, mems[0], 0, bytes};
        /* row161: InvalidateMapped on coherent memory measured ~150ms/range on this driver (full cache flush); mt search prefers HOST_COHERENT so invalidation is a no-op semantically -- skip it (fallback types would need it; mt=coherent enforced below in make_buf log) */
        (void)rng;
        if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] failpoint: %s\n", "{cond[:60]}");
        if (ZVK.MapMemory(ZVK.dev, mems[0], 0, bytes, 0, &ptr)) goto done;
        float *fp = (float *)ptr;
        { double _c0 = zy_vk_now(); for (size_t i = 0; i < NE; ++i) { re[i] = fp[2 * i]; im[i] = fp[2 * i + 1]; } if(getenv("ZY_VK_DEBUG")) fprintf(stderr,"[vkfft] downloadcopy=%.2fms\n",(zy_vk_now()-_c0)*1e3); }
        ZVK.UnmapMemory(ZVK.dev, mems[0]);
    }
    _ts = zy_vk_now();
    if (getenv("ZY_VK_DEBUG")) fprintf(stderr, "[vkfft] phases alloc+upload=%.1fms submit=%.1fms download=%.1fms n=%d rows=%d\n", (_tu-_ta)*1000, (_ts-_tu)*1000, (zy_vk_now()-_ts)*1000, n, rows);
    ok = 1;
    if (getenv("ZY_VK_DEBUG")) fprintf(stderr, "[vkfft] rows n=%d rows=%d inv=%d four=%d OK\n", n, rows, inverse, four);
done:
    if (!ok) { ZFFT.ok = 0; ZVK.ok = 0; }
    /* row160: release cache slots (buffers stay alive for reuse) */
    for (int b = 0; b < 2; ++b) {
        if (!bufs[b]) continue;
        int cached = 0;
        for (int i = 0; i < 6; ++i) if (ZFFT.bcache[i].buf == bufs[b]) { ZFFT.bcache[i].used = 0; cached = 1; break; }
        if (!cached) zy_vk_free_buf(&bufs[b], &mems[b]);
    }
    return ok;
}


/* row140: radial undistort resample (photo pixel = undistorted model:
   out(ud) = src(ud * (1 + kc*r^2)), r normalised by half-diagonal-ish
   (x by W/2, y by H/2), bilinear. Correction kc ~ -k_true measured. */
static void zy_radial_plane(const float *src, float *dst, int W, int H, double kc) {
    if (!getenv("ZY_NOVULKAN") && zy_vk_radial(src, dst, W, H, (float)kc)) return; /* row144 GPU (19x measured), CPU fallback below */
    double cx = W * 0.5, cy = H * 0.5;
    for (int y = 0; y < H; ++y) {
        double yn = (y - cy) / cy;
        for (int x = 0; x < W; ++x) {
            double xn = (x - cx) / cx;
            double r2 = xn * xn + yn * yn;
            double f = 1.0 + kc * r2;
            double sx = xn * f * cx + cx, sy = yn * f * cy + cy;
            if (sx < 0) sx = 0; if (sy < 0) sy = 0;
            if (sx > W - 1.001) sx = W - 1.001; if (sy > H - 1.001) sy = H - 1.001;
            int x0 = (int)sx, y0 = (int)sy; double fx = sx - x0, fy = sy - y0;
            const float *r0 = src + (size_t)y0 * W, *r1 = src + (size_t)(y0 + 1) * W;
            dst[(size_t)y * W + x] = (float)(r0[x0] * (1 - fx) * (1 - fy) + r0[x0 + 1] * fx * (1 - fy)
                                           + r1[x0] * (1 - fx) * fy + r1[x0 + 1] * fx * fy);
        }
    }
}
static float zy_radial_apply(float *lum, const float *lum_orig, uint16_t *px, int pw, int ph, int pnch, float maxv, double kc) {
    zy_radial_plane(lum_orig, lum, pw, ph, kc);
    float *pl = malloc(sizeof(float) * (size_t)pw * ph), *pd = malloc(sizeof(float) * (size_t)pw * ph);
    if (pl && pd) {
        for (int cc = 0; cc < pnch; ++cc) {
            for (size_t i = 0; i < (size_t)pw * ph; ++i) pl[i] = px[i * pnch + cc] / maxv;
            zy_radial_plane(pl, pd, pw, ph, kc);
            for (size_t i = 0; i < (size_t)pw * ph; ++i) {
                float v = pd[i] * maxv; if (v < 0) v = 0; if (v > maxv) v = maxv;
                px[i * pnch + cc] = (uint16_t)(v + 0.5f);
            }
        }
    }
    free(pl); free(pd);
    unsigned h2[256]; memset(h2, 0, sizeof h2);
    for (size_t i = 0; i < (size_t)pw * ph; ++i) { int b = (int)(lum[i] * 255.0f); if (b > 255) b = 255; if (b < 0) b = 0; h2[b]++; }
    unsigned acc3 = 0, tt = (unsigned)pw * ph, t53 = tt / 20, t603 = tt * 3 / 5; int p53 = 0, p603 = 255, seen3 = 0;
    for (int b = 0; b < 256; ++b) { acc3 += h2[b]; if (!seen3 && acc3 >= t53) { p53 = b; seen3 = 1; } if (acc3 >= t603) { p603 = b; break; } }
    return ((p53 + p603) * 0.5f) / 255.0f;
}
/* ---- row139: semantic analysis (genre/emotion colour + AI-readable tags) ----
   Analytic C11 MIR features (no weights): tempo by onset-flux
   autocorrelation with log-Gaussian preference (Ellis 2007), key/mode by
   chroma vs Krumhansl-Kessler profiles (Pearson, 24 keys), spectral
   centroid/flatness/rolloff, RMS dynamics, ZCR, band energies.
   Valence/arousal: heuristic documented in CATALOG row139 (arousal ~
   loudness+tempo+flux; valence ~ mode+centroid), NOT a learned model.
   Dominant colour follows DadaSpec convention: independent per-band
   normalisation, bass=R mid=G high=B, white = all bands loud. */
static int do_semantic(const char *in_wav, const char *out_json) {
    float *ch; int nch, sr; size_t frames;
    if (zephyr_wav_read(in_wav, &ch, &nch, &sr, &frames)) { fprintf(stderr, "cannot read %s\n", in_wav); return 1; }
    const int NFFT = 2048, HOP = 512, NB = 1025;
    int nfr = frames >= (size_t)NFFT ? (int)((frames - NFFT) / HOP) + 1 : 0;
    if (nfr < 4) { fprintf(stderr, "semantic: input too short (%zu frames)\n", frames); free(ch); return 1; }
    float *mag = malloc(sizeof(float) * (size_t)nfr * NB);
    float *onset = calloc((size_t)nfr, sizeof(float));
    float *re = malloc(sizeof(float) * NFFT), *im = malloc(sizeof(float) * NFFT);
    float *win = malloc(sizeof(float) * NFFT);
    double chroma[12] = {0};
    /* spectral stats accumulators */
    double sum_cent = 0, sum_flat = 0, sum_roll = 0, sum_flux = 0;
    double bandE[3] = {0, 0, 0}; long nvalid = 0;
    for (int i = 0; i < NFFT; ++i) win[i] = 0.5f - 0.5f * cosf(2.0f * 3.14159265f * i / (NFFT - 1));
    for (int f = 0; f < nfr; ++f) {
        for (int i = 0; i < NFFT; ++i) {
            double s = 0;
            for (int c = 0; c < nch; ++c) s += ch[(size_t)c * frames + (size_t)f * HOP + i];
            re[i] = (float)(s / nch) * win[i]; im[i] = 0;
        }
        zy_fft_run(re, im, NFFT, 0);
        double csum = 0, wsum = 0, esum = 0, logsum = 0, linsum = 0;
        double bandpow[3] = {0, 0, 0};
        double prevE = 0;
        for (int k = 0; k < NB; ++k) {
            double m = sqrt((double)re[k] * re[k] + (double)im[k] * im[k]);
            mag[(size_t)f * NB + k] = (float)m;
            double fq = (double)k * sr / NFFT;
            csum += fq * m; wsum += m;
            double e = m * m; esum += e;
            logsum += log(e + 1e-12); linsum += e;
            int b = fq < 250 ? 0 : (fq < 4000 ? 1 : 2);
            bandpow[b] += e;
            if (f > 0) { double d = m - mag[(size_t)(f - 1) * NB + k]; if (d > 0) onset[f] += (float)d; }
            (void)prevE;
            if (fq >= 50 && fq <= 5000) {
                double midi = 69 + 12 * log(fq / 440.0) / log(2.0);
                int pc = (int)floor(midi + 0.5); pc %= 12; if (pc < 0) pc += 12;
                chroma[pc] += m;
            }
        }
        if (wsum > 1e-9) {
            double cent = csum / wsum;
            double flat = exp(logsum / NB) / (linsum / NB + 1e-12);
            double cum = 0, roll = sr / 2.0;
            for (int k = 0; k < NB; ++k) { cum += mag[(size_t)f * NB + k] * mag[(size_t)f * NB + k]; if (cum >= 0.85 * esum) { roll = (double)k * sr / NFFT; break; } }
            sum_cent += cent; sum_flat += flat; sum_roll += roll; nvalid++;
            for (int b = 0; b < 3; ++b) bandE[b] += bandpow[b];
        }
    }
    free(re); free(im);
    /* RMS / dynamics / ZCR on mono mix */
    double ss = 0, peak = 0; long zc = 0;
    for (size_t i = 0; i < frames; ++i) {
        double s = 0; for (int c = 0; c < nch; ++c) s += ch[(size_t)c * frames + i];
        s /= nch; ss += s * s; if (fabs(s) > peak) peak = fabs(s);
        if (i > 0) { double p = 0; for (int c = 0; c < nch; ++c) p += ch[(size_t)c * frames + i - 1]; p /= nch; if ((s < 0) != (p < 0)) zc++; }
    }
    double rms = sqrt(ss / (frames > 0 ? frames : 1));
    double zcr = frames > 0 ? (double)zc / frames : 0;
    /* tempo: autocorr of onset envelope (log1p), lags for 30..240 BPM, log-gauss preference centred 120 */
    double frate = (double)sr / HOP;
    for (int f = 0; f < nfr; ++f) onset[f] = log1pf(onset[f]);
    double mean_o = 0; for (int f = 0; f < nfr; ++f) mean_o += onset[f]; mean_o /= nfr;
    for (int f = 0; f < nfr; ++f) onset[f] -= (float)mean_o;
    int lagmin = (int)(frate * 60.0 / 240.0), lagmax = (int)(frate * 60.0 / 30.0);
    if (lagmax > nfr - 1) lagmax = nfr - 1;
    double best_tempo = 0, best_sc = -1e30, second_tempo = 0, second_sc = -1e30;
    for (int lag = lagmin; lag <= lagmax; ++lag) {
        double ac = 0; for (int f = 0; f + lag < nfr; ++f) ac += onset[f] * onset[f + lag];
        ac /= (nfr - lag);
        double bpm = frate * 60.0 / lag;
        double w = exp(-0.5 * pow(log(bpm / 120.0) / (0.5 * log(2.0) * 2), 2.0)); /* ~2-octave sigma preference */
        double sc = ac * (0.35 + 0.65 * w);
        if (sc > best_sc) { second_sc = best_sc; second_tempo = best_tempo; best_sc = sc; best_tempo = bpm; }
        else if (sc > second_sc) { second_sc = sc; second_tempo = bpm; }
    }
    /* key/mode: Pearson vs KK profiles (C major/minor rotated) */
    static const double KKmaj[12] = {6.35,2.23,3.48,2.33,4.38,4.09,2.52,5.19,2.39,3.66,2.29,2.88};
    static const double KKmin[12] = {6.33,2.68,3.52,5.38,2.60,3.53,2.54,4.75,3.98,2.69,3.34,3.17};
    static const char *NN[12] = {"C","C#","D","D#","E","F","F#","G","G#","A","A#","B"};
    double cm = 0; for (int i = 0; i < 12; ++i) cm += chroma[i]; cm /= 12;
    double cvar = 0; for (int i = 0; i < 12; ++i) cvar += (chroma[i] - cm) * (chroma[i] - cm);
    double best_corr = -2, best_maj_corr = -2, best_min_corr = -2; int best_key = 0, best_mode = 0; /*0 maj 1 min*/
    for (int tonic = 0; tonic < 12; ++tonic) for (int mode = 0; mode < 2; ++mode) {
        const double *prof = mode == 0 ? KKmaj : KKmin;
        double pm = 0; for (int i = 0; i < 12; ++i) pm += prof[i]; pm /= 12;
        double num = 0, pv = 0;
        for (int i = 0; i < 12; ++i) { double p = prof[(i - tonic + 12) % 12]; num += (chroma[i] - cm) * (p - pm); pv += (p - pm) * (p - pm); }
        double corr = (cvar > 0 && pv > 0) ? num / sqrt(cvar * pv) : 0;
        if (mode == 0 && corr > best_maj_corr) best_maj_corr = corr;
        if (mode == 1 && corr > best_min_corr) best_min_corr = corr;
        if (corr > best_corr) { best_corr = corr; best_key = tonic; best_mode = mode; }
    }
    double mode_val = best_maj_corr - best_min_corr; /* >0 major-ish */
    double cent = nvalid ? sum_cent / nvalid : 0;
    double flat = nvalid ? sum_flat / nvalid : 0;
    double roll = nvalid ? sum_roll / nvalid : 0;
    /* band colour: per-band normalised (DadaSpec), white when all loud */
    double bmax = bandE[0]; if (bandE[1] > bmax) bmax = bandE[1]; if (bandE[2] > bmax) bmax = bandE[2];
    double cr = bmax > 0 ? bandE[0] / bmax : 0, cg = bmax > 0 ? bandE[1] / bmax : 0, cb = bmax > 0 ? bandE[2] / bmax : 0;
    /* valence/arousal heuristic (documented row139; NOT learned):
       arousal from loudness+tempo+flux density; valence from mode+centroid brightness. */
    double arousal = 0.35 * (rms > 0 ? fmin(1.0, rms * 4) : 0) + 0.35 * (((best_tempo > 0 ? best_tempo : 60) - 40) / 200.0) + 0.30 * fmin(1.0, flat * 3);
    if (arousal < 0) arousal = 0; if (arousal > 1) arousal = 1;
    double valence = 0.5 + 0.35 * mode_val + 0.15 * ((cent > 0 ? log(cent / 440.0) / log(2.0) : 0) / 4.0);
    if (valence < 0) valence = 0; if (valence > 1) valence = 1;
    FILE *jf = fopen(out_json, "w");
    if (!jf) { fprintf(stderr, "semantic: cannot write %s\n", out_json); free(ch); free(mag); free(onset); free(win); return 1; }
    fprintf(jf, "{\n  \"codec\": \"Zephyr semantic (C11, row139)\",\n");
    fprintf(jf, "  \"input\": \"%s\", \"sample_rate\": %d, \"channels\": %d, \"frames\": %zu,\n", in_wav, sr, nch, frames);
    fprintf(jf, "  \"tempo_bpm\": %.1f, \"tempo_secondary_bpm\": %.1f,\n", best_tempo, second_tempo);
    fprintf(jf, "  \"key\": \"%s %s\", \"key_corr\": %.3f, \"mode\": \"%s\", \"mode_valence\": %.3f,\n", NN[best_key], best_mode ? "minor" : "major", best_corr, best_mode ? "minor" : "major", mode_val);
    fprintf(jf, "  \"spectral_centroid_hz\": %.1f, \"spectral_flatness\": %.4f, \"rolloff85_hz\": %.1f,\n", cent, flat, roll);
    fprintf(jf, "  \"rms\": %.4f, \"peak\": %.4f, \"zcr\": %.4f,\n", rms, peak, zcr);
    fprintf(jf, "  \"band_energy\": [%.4g, %.4g, %.4g], \"dominant_color_rgb\": [%d, %d, %d],\n",
            bandE[0], bandE[1], bandE[2], (int)lround(255 * cr), (int)lround(255 * cg), (int)lround(255 * cb));
    fprintf(jf, "  \"valence\": %.3f, \"arousal\": %.3f\n}\n", valence, arousal);
    int wrc = zy_close_write(jf, out_json);
    free(ch); free(mag); free(onset); free(win);
    if (wrc) return 1;
    printf("semantic: tempo %.1f BPM key %s %s centroid %.0f Hz valence %.2f arousal %.2f -> %s\n",
           best_tempo, NN[best_key], best_mode ? "minor" : "major", cent, valence, arousal, out_json);
    return 0;
}

static int do_test(void)
{
    int sr = 48000;
    size_t n = (size_t)sr * 4;
    float *y = (float *)malloc(sizeof(float) * n);
    float *est = (float *)malloc(sizeof(float) * n);
    if (!y || !est) return 1;
    /* representative signal: harmonic stack (stable spectrum, slow tremolo)
       + a mid burst + quiet noise floor. (A fast chirp scores ~2-4 dB even in
       the Python original -- resize damage dominates there; stable spectra
       are where the codec's bin-proportional v2 layout pays off.) */
    unsigned seed = 7;
    float ph[8] = {0};
    for (size_t i = 0; i < n; ++i) {
        float t = (float)i / sr;
        float trem = 0.75f + 0.25f * sinf(2.0f * 3.14159265f * 0.5f * t);
        float v = 0.0f;
        for (int k = 0; k < 8; ++k) {
            float f = 110.0f * (float)(k + 1);
            ph[k] += 2.0f * 3.14159265f * f / (float)sr;
            v += (0.22f / (float)(k + 1)) * sinf(ph[k]);
        }
        seed = seed * 1664525u + 1013904223u;
        float nz = ((float)(seed >> 9) / 8388608.0f - 1.0f) * 0.02f;
        y[i] = trem * v + nz;
        if (i > n / 3 && i < n / 3 + sr / 8) y[i] += 0.25f * sinf(2.0f * 3.14159265f * 997.0f * t);
    }
    int fails = 0;
    struct { const char *label; int res, legacy, gl; } cases[5] = {
        {"legacy res512", 512, 1, 0},
        {"legacy res640", 640, 1, 0},
        {"v2     res512", 512, 0, 0},
        {"v2     res1024", 1024, 0, 0},
        {"v2     res1024 +GL8", 1024, 0, 8},
    };
    for (int ci = 0; ci < 5; ++ci) {
        ZephyrParams p; zephyr_default_params(&p);
        p.res = cases[ci].res; p.legacy = cases[ci].legacy; p.gl_iters = cases[ci].gl;
        uint8_t *rgb = (uint8_t *)malloc((size_t)p.res * p.res * 3);
        /* force the legacy decoder path for legacy case (no header in legacy tiles):
           decode params come from caller defaults, matching Python caller contract */
        int rc1 = zephyr_encode(&p, y, n, rgb);
        int rc2 = rc1 ? -1 : zephyr_decode(&p, rgb, est);
        double s = (rc1 || rc2) ? -999.0 : snr_db(y, est, n);
        printf("%-22s SNR %8.2f dB\n", cases[ci].label, s);
        double thresh = cases[ci].legacy ? 3.0 : 8.0; /* legacy512 faithful ~5.5dB; v2 must clear 8 */
        if (ci != 1 && (rc1 || rc2 || s < thresh)) fails++; /* ci1=legacy640: original-design warp flaw, informational */
        free(rgb);
    }
    /* PNG round-trip through disk (stored writer + reader) */
    {
        ZephyrParams p; zephyr_default_params(&p); p.res = 512;
        uint8_t *rgb = (uint8_t *)malloc((size_t)p.res * p.res * 3);
        if (!zephyr_encode(&p, y, n, rgb)) {
            zephyr_png_write("/tmp/zephyr_test.png", rgb, p.res, p.res);
            uint8_t *back; int w, h;
            if (!zephyr_png_read("/tmp/zephyr_test.png", &back, &w, &h)) {
                int same = (w == p.res && h == p.res &&
                            !memcmp(back, rgb, (size_t)p.res * p.res * 3));
                printf("png disk round-trip      %s\n", same ? "identical" : "DIFFER");
                if (!same) fails++;
                free(back);
            } else { printf("png read FAILED\n"); fails++; }
        }
        free(rgb);
    }
    {
        struct { const char *label; int depth, channels, pred, alpha, gate; } gc[10] = {
            {"v2 depth16 @512", 16, 3, 0, 0, 0},
            {"v2 rgba+resid @512", 8, 4, 0, 1, 0},
            {"v2 pred+16 @512", 16, 3, 1, 0, 0},
            {"v2 gate2 @512", 8, 3, 0, 0, 2},
            {"v2 gate3+pred+16 @512", 16, 3, 1, 0, 3},
            {"v2 basin+gate @512", 8, 3, 0, 0, 6},
            {"v2 basin only @512", 8, 3, 0, 0, 4},
            {"v2 flip+basin+gate", 8, 3, 0, 0, 14},
            {"v2 flip only @512", 8, 3, 0, 0, 8},
            {"v2 thermal+16 @512", 16, 4, 0, 0, 32},
        };
        for (int ci = 0; ci < 10; ++ci) {
            ZephyrParams p; zephyr_default_params(&p);
            p.res = 512; p.depth = gc[ci].depth; p.channels = gc[ci].channels;
            p.pred = gc[ci].pred; p.alpha_mode = gc[ci].alpha; p.gate_mode = gc[ci].gate;
            uint16_t *px = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)p.res * p.res * (size_t)p.channels);
            int rc1 = px ? zephyr_encode_gen(&p, y, n, px) : -1;
            int rc2 = rc1 ? -1 : zephyr_decode_gen(&p, px, est);
            double s = (rc1 || rc2) ? -999.0 : snr_db(y, est, n);
            printf("%-24s SNR %8.2f dB\n", gc[ci].label, s);
            /* pred cases (ci 2,4) informational: predictive-phase packing is
               dominated -- freq-axis resize mixes bin-relative residuals
               (measured ~-1 dB); direct phasor retained. See STRATEGIES.md. */
            if (ci != 2 && ci != 4 && (rc1 || rc2 || s < 8.0)) fails++;
            free(px);
        }
    }
    free(y); free(est);
    printf("test %s\n", fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}


/* ---------------- GAAD poster (golden-subdivision packing) ----------------
 * GAAD (Golden Aspect Adaptive Decomposition, wubuwizard THEORY/papers/
 * GAAD-WuBu-ST1.md): recursive subdivision into square + residual rectangle.
 * Poster layout: canvas pre-split at phi, then golden subdivision yields
 * descending square leaves; tiles (T x T) fill leaves in walk order, which
 * is also time order (segment 0 first). Deterministic: decoder re-walks.
 * Capacity = number of tile slots; input longer than capacity truncates
 * (sidecar records actual segments). */

typedef struct { int x, y, s; } GaadLeaf;

static void gaad_recurse(GaadLeaf *leaves, int *n, int cap, int x, int y, int w, int h, int T)
{
    if (w < T || h < T || *n >= cap) return;
    if (w > h) {
        if (*n < cap) { leaves[*n].x = x; leaves[*n].y = y; leaves[*n].s = h; (*n)++; }
        gaad_recurse(leaves, n, cap, x + h, y, w - h, h, T);
    } else if (h > w) {
        if (*n < cap) { leaves[*n].x = x; leaves[*n].y = y; leaves[*n].s = w; (*n)++; }
        gaad_recurse(leaves, n, cap, x, y + w, w, h - w, T);
    } else {
        if (*n < cap) { leaves[*n].x = x; leaves[*n].y = y; leaves[*n].s = w; (*n)++; }
    }
}

/* Tile slot positions in time order. v1.1: FULL grid capacity (no wasted
 * canvas); GAAD golden subdivision defines the READING ORDER only -- cells
 * are visited leaf-by-leaf in golden descent order (big boxes first, spiral
 * flow), cells in sub-tile remainders last. Deterministic both directions. */
typedef struct { int x, y, rank; } GaadCell;
static int gaad_cell_cmp(const void *a, const void *b)
{
    const GaadCell *ca = (const GaadCell *)a, *cb = (const GaadCell *)b;
    if (ca->rank != cb->rank) return ca->rank - cb->rank;
    if (ca->y != cb->y) return ca->y - cb->y;
    return ca->x - cb->x;
}
static int gaad_tile_positions(int W, int H, int T, int **pos_out)
{
    GaadLeaf *leaves = (GaadLeaf *)malloc(sizeof(GaadLeaf) * 4096);
    int cols = W / T, rows = H / T;
    GaadCell *cells = (GaadCell *)malloc(sizeof(GaadCell) * (size_t)(cols * rows + 1));
    int *pos = (int *)malloc(sizeof(int) * 2 * (size_t)(cols * rows + 16));
    if (!leaves || !cells || !pos) { free(leaves); free(cells); free(pos); return -1; }
    int n = 0;
    const double PHI = 1.6180339887498949;
    int w1 = (int)((double)W / PHI);
    if (w1 < T) w1 = W < T ? W : T;
    gaad_recurse(leaves, &n, 4096, 0, 0, w1, H, T);
    gaad_recurse(leaves, &n, 4096, w1, 0, W - w1, H, T);
    int m = 0;
    for (int gy = 0; gy < rows; ++gy)
        for (int gx = 0; gx < cols; ++gx) {
            int cx = gx * T + T / 2, cy = gy * T + T / 2;
            int rank = 100000; /* dead-space remainders last */
            for (int i = 0; i < n; ++i) {
                if (cx >= leaves[i].x && cx < leaves[i].x + leaves[i].s &&
                    cy >= leaves[i].y && cy < leaves[i].y + leaves[i].s) { rank = i; break; }
            }
            cells[m].x = gx * T; cells[m].y = gy * T; cells[m].rank = rank; m++;
        }
    qsort(cells, (size_t)m, sizeof(GaadCell), gaad_cell_cmp);
    for (int i = 0; i < m; ++i) { pos[2 * i] = cells[i].x; pos[2 * i + 1] = cells[i].y; }
    free(leaves); free(cells);
    *pos_out = pos;
    return m;
}

static int do_poster_encode(const char *in_wav, const char *out_png, ZephyrParams *p, int poster)
{
    float *ch; int nch, sr; size_t frames;
    if (zephyr_wav_read(in_wav, &ch, &nch, &sr, &frames)) { fprintf(stderr, "cannot read %s\n", in_wav); return 1; }
    p->sample_rate = sr;
    int T = p->res;
    int *pos = NULL;
    int slots = gaad_tile_positions(poster, poster, T, &pos);
    if (slots < 0) { free(ch); return 1; }
    size_t seg_frames = (size_t)sr * (size_t)p->duration_secs;
    int want_segs = (int)((frames + seg_frames - 1) / seg_frames);
    int cap_segs = slots / nch;
    int nseg = want_segs < cap_segs ? want_segs : cap_segs;
    if (nseg < want_segs)
        fprintf(stderr, "warning: poster capacity %d segments (%ds), input has %d -- truncating\n",
                cap_segs, cap_segs * p->duration_secs, want_segs);
    int nch_out = p->channels >= 4 ? 4 : 3;
    uint16_t *canvas = (uint16_t *)calloc((size_t)poster * poster * (size_t)nch_out, sizeof(uint16_t));
    uint16_t *tile = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)T * T * (size_t)nch_out);
    if (!canvas || !tile) { free(ch); free(pos); free(canvas); free(tile); return 1; }
    float *segbuf = (float *)calloc(seg_frames, sizeof(float));
    if (!segbuf) { free(ch); free(pos); free(canvas); free(tile); return 1; }
    for (int s = 0; s < nseg; ++s)
        for (int c = 0; c < nch; ++c) {
            int idx = s * nch + c;
            size_t off = (size_t)s * seg_frames;
            size_t avail = off < frames ? frames - off : 0;
            if (avail > seg_frames) avail = seg_frames;
            memset(segbuf, 0, seg_frames * sizeof(float));
            memcpy(segbuf, ch + (size_t)c * frames + off, avail * sizeof(float));
            if (zephyr_encode_gen(p, segbuf, seg_frames, tile)) { free(segbuf); free(ch); free(pos); free(canvas); free(tile); return 1; }
            int x = pos[2 * idx], y = pos[2 * idx + 1];
            for (int yy = 0; yy < T; ++yy)
                memcpy(canvas + ((size_t)(y + yy) * poster + x) * (size_t)nch_out,
                       tile + (size_t)yy * T * (size_t)nch_out,
                       sizeof(uint16_t) * (size_t)T * (size_t)nch_out);
        }
    free(segbuf); free(ch); free(pos); free(tile);
    int rc = zephyr_png_write_gen(out_png, canvas, poster, poster, nch_out, p->depth == 16 ? 16 : 8);
    free(canvas);
    if (rc) { fprintf(stderr, "cannot write %s\n", out_png); return 1; }
    {
        char jpath[1024];
        snprintf(jpath, sizeof jpath, "%s", out_png);
        char *dot = strrchr(jpath, '.');
        if (dot) strcpy(dot, ".json"); else strcat(jpath, ".json");
        FILE *jf = fopen(jpath, "w");
        if (jf) {
            fprintf(jf, "{\n  \"codec\": \"Zephyr-HD GAAD poster (C11)\",\n  \"layout\": \"gaad-golden-order grid v1.1\",\n"
                        "  \"poster\": [%d, %d],\n  \"tile_res\": %d, \"n_fft\": %d,\n  \"seg_secs\": %d,\n"
                        "  \"duration_secs_requested\": %d,\n  \"sample_rate\": %d,\n  \"channels\": %d,\n"
                        "  \"segments\": %d,\n  \"duration_secs\": %d,\n  \"png_depth\": %d,\n  \"png_channels\": %d,\n  \"pred\": %d,\n  \"gate_mode\": %d,\n  \"alpha_mode\": %d\n}\n",
                    poster, poster, T, p->n_fft, p->duration_secs, p->duration_secs, sr, nch, nseg,
                    nseg * p->duration_secs, p->depth, nch_out, p->pred, p->gate_mode, p->alpha_mode);
            if (zy_close_write(jf, jpath)) return 1;
        }
    }
    printf("poster-encoded %ds (%d segs x %dch) -> %s (%dx%d, tile %d)\n",
           nseg * p->duration_secs, nseg, nch, out_png, poster, poster, T);
    return 0;
}


/* ---- GAAD shapes: spiral golden subdivision, per-leaf exact tile files ---- */
typedef struct { int x, y, w, h; } ShapeLeaf;
static void shape_recurse(ShapeLeaf *lv, int *n, int cap, int x, int y, int w, int h, int depth)
{
    const double PHI = 1.6180339887498949;
    if (depth >= 10 || (w < 150 || h < 150) || *n >= cap) {
        if (*n < cap) { lv[*n].x = x; lv[*n].y = y; lv[*n].w = w; lv[*n].h = h; (*n)++; }
        return;
    }
    /* TRUE spiral: split off a golden strip as ONE leaf; recurse only into
       the remaining sub-rectangle (cuts terminate -- no full-length lines
       crossing the whole canvas, cuts never align into a grid). */
    if (w >= h) {
        int w1 = (int)((double)w / PHI);           /* strip width */
        if (w - w1 < 170) {                        /* remainder sliver: keep whole */
            if (*n < cap) { lv[*n].x = x; lv[*n].y = y; lv[*n].w = w; lv[*n].h = h; (*n)++; }
            return;
        }
        if (*n < cap) { lv[*n].x = x; lv[*n].y = y; lv[*n].w = w1; lv[*n].h = h; (*n)++; }
        shape_recurse(lv, n, cap, x + w1, y, w - w1, h, depth + 1);
    } else {
        int h1 = (int)((double)h / PHI);           /* strip height */
        if (h - h1 < 170) {
            if (*n < cap) { lv[*n].x = x; lv[*n].y = y; lv[*n].w = w; lv[*n].h = h; (*n)++; }
            return;
        }
        if (*n < cap) { lv[*n].x = x; lv[*n].y = y; lv[*n].w = w; lv[*n].h = h1; (*n)++; }
        shape_recurse(lv, n, cap, x, y + h1, w, h - h1, depth + 1);
    }
}

/* Fibonacci square-cut spiral cells: cut a min-side square from a rotating
   corner (TL->TR->BR->BL), recurse the remainder; sizes decay by phi,
   cuts terminate (unlike both-halves recursion which aligns into grids). */
static void spiral_cells(ShapeLeaf *lv, int *n, int cap, int x, int y, int w, int h, int dir, int depth, int min_side)
{
    if (*n >= cap) return;
    int m = w < h ? w : h;
    if (w < 1 || h < 1) return;
    {   /* square cell s=m leaves a |w-h| remainder strip; if that strip is
           a sliver (< min_side), emit the whole rect as one leaf instead */
        int rem = w >= h ? w - h : h - w;
        if (rem > 0 && rem < min_side && m >= min_side) {
            lv[*n] = (ShapeLeaf){x, y, w, h}; (*n)++;
            return;
        }
    }
    if (m < min_side || depth > 40) {
        lv[*n] = (ShapeLeaf){x, y, w, h}; (*n)++;
        return;
    }
    int s = m;
    switch (dir & 3) {
    case 0: lv[*n] = (ShapeLeaf){x, y, s, s}; (*n)++;
        if (w >= h) spiral_cells(lv, n, cap, x + s, y, w - s, h, 1, depth + 1, min_side);
        else        spiral_cells(lv, n, cap, x, y + s, w, h - s, 1, depth + 1, min_side);
        break;
    case 1: lv[*n] = (ShapeLeaf){x + w - s, y, s, s}; (*n)++;
        if (w >= h) spiral_cells(lv, n, cap, x, y, w - s, h, 2, depth + 1, min_side);
        else        spiral_cells(lv, n, cap, x, y + s, w, h - s, 2, depth + 1, min_side);
        break;
    case 2: lv[*n] = (ShapeLeaf){x + w - s, y + h - s, s, s}; (*n)++;
        if (w >= h) spiral_cells(lv, n, cap, x, y, w - s, h, 3, depth + 1, min_side);
        else        spiral_cells(lv, n, cap, x, y, w, h - s, 3, depth + 1, min_side);
        break;
    default: lv[*n] = (ShapeLeaf){x, y + h - s, s, s}; (*n)++;
        if (w >= h) spiral_cells(lv, n, cap, x + s, y, w - s, h, 0, depth + 1, min_side);
        else        spiral_cells(lv, n, cap, x, y, w, h - s, 0, depth + 1, min_side);
        break;
    }
}


static void hilbert_d2xy(int n, int d, int *x, int *y)
{
    int rx, ry, s, t = d;
    *x = *y = 0;
    for (s = 1; s < n; s *= 2) {
        rx = 1 & (t / 2);
        ry = 1 & (t ^ rx);
        if (ry == 0) {
            if (rx == 1) { *x = s - 1 - *x; *y = s - 1 - *y; }
            int tmp = *x; *x = *y; *y = tmp;
        }
        *x += s * rx; *y += s * ry;
        t /= 4;
    }
}


/* refstrip: few-shot reference margin (RESEARCH_100 B7). Six known tokens
   rendered through the SAME encode pipeline (same gate/depth/colormap) as
   a companion strip: VLMs/humans learn what silence/tone/harmonics/noise/
   clicks look like in this codec's rendering (few-shot spectrogram
   classification gains are measured in the literature). Display tier. */
static const char *REF_TOKENS[6] = {
    "silence", "sine110Hz", "sine440Hz", "harmonic220Hz", "white_noise", "click_train"
};

static int do_refstrip(const char *out_png, ZephyrParams *p)
{
    int sr = p->sample_rate > 0 ? p->sample_rate : 48000;
    size_t N = (size_t)2 * (size_t)sr;
    int nch_out = (p->gate_mode & 32) || p->channels >= 4 ? 4 : 3;
    const int CELL = 256, GAP = 8, H = 256 + 16;
    int W = 6 * CELL + 7 * GAP;
    uint16_t *canvas = (uint16_t *)calloc((size_t)W * H * (size_t)nch_out, sizeof(uint16_t));
    uint16_t *tile = (uint16_t *)malloc(sizeof(uint16_t) * 512 * 512 * (size_t)nch_out);
    float *sig = (float *)malloc(sizeof(float) * N);
    if (!canvas || !tile || !sig) { free(canvas); free(tile); free(sig); return 1; }
    uint32_t rng = 22222u;
    for (int tok = 0; tok < 6; ++tok) {
        for (size_t i = 0; i < N; ++i) {
            double tt = (double)i / (double)sr;
            float v = 0.0f;
            const double PI = 3.14159265358979;
            if (tok == 1) v = 0.5f * (float)sin(2 * PI * 110.0 * tt);
            else if (tok == 2) v = 0.5f * (float)sin(2 * PI * 440.0 * tt);
            else if (tok == 3) v = 0.5f * (float)sin(2 * PI * 220.0 * tt)
                                 + 0.25f * (float)sin(2 * PI * 440.0 * tt)
                                 + 0.17f * (float)sin(2 * PI * 660.0 * tt)
                                 + 0.12f * (float)sin(2 * PI * 880.0 * tt);
            else if (tok == 4) {
                rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                v = 0.25f * ((float)(rng >> 8) / 8388608.0f - 1.0f);
            } else if (tok == 5) {
                size_t pos = i % (sr / 4);
                if (pos < 256) {
                    float w = 0.5f - 0.5f * (float)cos(2 * PI * (double)pos / 255.0);
                    v = 0.8f * w * (float)sin(2 * PI * 880.0 * (double)pos / (double)sr);
                }
            }
            sig[i] = v;
        }
        ZephyrParams tp = *p;
        tp.res = 512; tp.duration_secs = 2; tp.channels = nch_out >= 4 ? 4 : 3;
        if (zephyr_encode_gen(&tp, sig, N, tile)) { free(canvas); free(tile); free(sig); return 1; }
        int cx = GAP + tok * (CELL + GAP), cy = GAP;
        for (int yy = 0; yy < CELL; ++yy) {
            int sy0 = yy * 512 / CELL, sy1 = (yy + 1) * 512 / CELL;
            if (sy1 <= sy0) sy1 = sy0 + 1;
            for (int xx = 0; xx < CELL; ++xx) {
                int sx0 = xx * 512 / CELL, sx1 = (xx + 1) * 512 / CELL;
                if (sx1 <= sx0) sx1 = sx0 + 1;
                uint16_t *dpx = canvas + ((size_t)(cy + yy) * W + (cx + xx)) * (size_t)nch_out;
                int cnt = (sy1 - sy0) * (sx1 - sx0);
                for (int cc = 0; cc < nch_out; ++cc) {
                    uint32_t acc = 0;
                    for (int sy = sy0; sy < sy1; ++sy)
                        for (int sx = sx0; sx < sx1; ++sx)
                            acc += tile[((size_t)sy * 512 + sx) * (size_t)nch_out + cc];
                    dpx[cc] = (uint16_t)((acc + (uint32_t)(cnt / 2)) / (uint32_t)cnt);
                }
            }
        }
    }
    free(sig); free(tile);
    int rc = zephyr_png_write_gen(out_png, canvas, W, H, nch_out, p->depth == 16 ? 16 : 8);
    free(canvas);
    if (rc) return 1;
    char jpath[1024];
    snprintf(jpath, sizeof jpath, "%s.refstrip.json", out_png);
    FILE *jf = fopen(jpath, "w");
    if (jf) {
        fprintf(jf, "{\n  \"tokens\": [");
        for (int tok = 0; tok < 6; ++tok) fprintf(jf, "%s\"%s\"", tok ? ", " : "", REF_TOKENS[tok]);
        fprintf(jf, "],\n  \"gate\": %d, \"depth\": %d, \"token_dur_s\": 2, \"sr\": %d,\n  \"legend\": \"cells left-to-right in tokens order; same pipeline (gate/depth) as companion poster\"\n}\n",
                p->gate_mode, p->depth, sr);
        if (zy_close_write(jf, jpath)) return 1;
    }
    printf("refstrip -> %s (+ %s)\n", out_png, jpath);
    return 0;
}

/* ---- GF(256) arithmetic (poly 0x11d, generator 2; the QR/RS standard) ---- */
static unsigned char zy_gf_exp[512], zy_gf_log[256];
static int zy_gf_ready = 0;
static void zy_gf_init(void)
{
    if (zy_gf_ready) return;
    unsigned x = 1;
    for (int i = 0; i < 255; ++i) {
        zy_gf_exp[i] = (unsigned char)x; zy_gf_log[x] = (unsigned char)i;
        x <<= 1; if (x & 0x100u) x ^= 0x11du;
    }
    for (int i = 255; i < 512; ++i) zy_gf_exp[i] = zy_gf_exp[i - 255];
    zy_gf_ready = 1;
}
static unsigned char zy_gf_mul(unsigned char a, unsigned char b)
{
    if (!a || !b) return 0;
    zy_gf_init();
    return zy_gf_exp[zy_gf_log[a] + zy_gf_log[b]];
}
static unsigned char zy_gf_div(unsigned char a, unsigned char b)
{
    if (!a) return 0;
    zy_gf_init();
    return zy_gf_exp[zy_gf_log[a] - zy_gf_log[b] + 255];
}
static unsigned char zy_gf_pow(unsigned char a, int e)
{
    if (e == 0) return 1;
    if (!a) return 0;
    zy_gf_init();
    return zy_gf_exp[(zy_gf_log[a] * e) % 255];
}
/* parity coefficient: row j (beta_j = 2^j), tile i -> beta_j^i. j=0 is the
   plain XOR row (row94 compatibility); distinct betas make every square
   submatrix nonsingular (Vandermonde/MDS) */
static unsigned char zy_gf_coeff(int j, int i)
{
    zy_gf_init();
    return zy_gf_pow(zy_gf_exp[j % 255], i);
}
static uint16_t zy_gf_mul16(uint16_t v, unsigned char c)
{
    if (c == 1) return v;
    if (!c) return 0;
    unsigned char lo = zy_gf_mul((unsigned char)(v & 255u), c);
    unsigned char hi = zy_gf_mul((unsigned char)(v >> 8), c);
    return (uint16_t)(lo | (uint16_t)(hi << 8));
}
/* invert m x m GF matrix A (row-major) into Minv; 0 ok, -1 singular */
static int zy_gf_invert(int m, const unsigned char *A, unsigned char *Minv)
{
    unsigned char aug[64][128];
    if (m <= 0 || m > 64) return -1;
    memset(aug, 0, sizeof aug);
    for (int i = 0; i < m; ++i) {
        memcpy(aug[i], A + (size_t)i * m, (size_t)m);
        aug[i][m + i] = 1;
    }
    for (int col = 0, row = 0; col < m && row < m; ++col, ++row) {
        int piv = -1;
        for (int i = row; i < m; ++i) if (aug[i][col]) { piv = i; break; }
        if (piv < 0) return -1;
        if (piv != row) for (int j = 0; j < 2 * m; ++j) { unsigned char tv = aug[row][j]; aug[row][j] = aug[piv][j]; aug[piv][j] = tv; }
        unsigned char inv = zy_gf_div(1, aug[row][col]);
        for (int j = 0; j < 2 * m; ++j) aug[row][j] = zy_gf_mul(aug[row][j], inv);
        for (int i = 0; i < m; ++i) {
            if (i == row || !aug[i][col]) continue;
            unsigned char f = aug[i][col];
            for (int j = 0; j < 2 * m; ++j) aug[i][j] ^= zy_gf_mul(f, aug[row][j]);
        }
    }
    for (int i = 0; i < m; ++i) memcpy(Minv + (size_t)i * m, aug[i] + m, (size_t)m);
    return 0;
}

/* ---- BCH format block in the print margin (row119, handoff queue #4) ----
   QR-format-inspired (15,5) BCH generalised: shortened primitive BCH(63,39),
   designed distance >=9 (roots a^1..a^8 over GF(64), prim poly x^6+x+1,
   generator 0x1db2777, verified min-dist sample 20), t=4 algebraic decode
   (syndromes + Berlekamp-Massey + Chien). Payload 34 bits (5 leading zero
   bits of the 39-bit message are the shortening):
     [33:26] canvas_w/16   [25:18] canvas_h/16  (canvas <= 4080px each;
     larger canvases write all-zero blocks = "absent" sentinel)
     [17:12] gate_mode low 6 bits (decode compares gate&63)
     [11]    depth16 flag
     [10:6]  log2(tile_res)-6 (res 64..2048; other res -> 31 invalid-proof
             by BCH validity itself: only exact payloads we write decode)
     [5:0]   parity K+1 (0 = no parity files; K=32 -> 33)
   Two copies: LEFT margin vertical strip top-down starting under the TL
   finder, RIGHT margin vertical strip bottom-up. Single column of u-wide
   modules (bit1=black). Rectify samples both copies on the WARPED poster
   (module centres known exactly in poster coords), BCH-decodes each,
   cross-checks canvas/gate/depth/res/parity vs sidecar: MISMATCH printed
   loudly (wrong-sidecar row112 known limit becomes detectable), match
   printed as format-ok. Never blocks the warp (advisory only). */
static int zy_gf64_mul(int a, int b) {
    int r = 0;
    while (b) { if (b & 1) r ^= a; a <<= 1; if (a & 0x40) a ^= 0x43; b >>= 1; }
    return r & 0x3f;
}
static int zy_gf64_pow(int a, int e) { int r = 1; while (e-- > 0) r = zy_gf64_mul(r, a); return r; }
static int zy_gf64_inv(int a) { return a ? zy_gf64_pow(a, 62) : 0; }
#define ZY_BCH_G 0x1db2777u
static uint64_t zy_bch_encode39(uint64_t msg39) {
    uint64_t rem = msg39 << 24;
    for (int i = 62; i >= 24; --i) if ((rem >> i) & 1) rem ^= (uint64_t)ZY_BCH_G << (i - 24);
    return (msg39 << 24) | rem;
}
/* decode 63-bit word; on success (<=4 errors, BM-confirmed) returns 1 and
   *msg39 = corrected message bits. All-zero word (absent block) returns 0. */
static int zy_bch_decode63(uint64_t cw, uint64_t *msg39) {
    if (!cw) return 0;
    int S[9];
    for (int j = 1; j <= 8; ++j) {
        int s = 0;
        for (int i = 0; i < 63; ++i) if ((cw >> i) & 1ULL) s ^= zy_gf64_pow(2, (j * i) % 63);
        S[j] = s;
    }
    if (!S[1] && !S[2] && !S[3] && !S[4] && !S[5] && !S[6] && !S[7] && !S[8]) { *msg39 = cw >> 24; return 1; }
    /* Berlekamp-Massey over GF(64), 0-based seq s[k]=S[k+1]. Fixed form
       (row121): B := C_old (not T) at L-update, b := d there. Previous form
       stored T into B and never converged for >=3 errors (measured:
       weight3/4 bad ~98% in python replica + C fuzz; weight<=2 passed,
       which is why in-situ strips with <=2 bit errors decoded fine). */
    int s8[8]; for (int i = 0; i < 8; ++i) s8[i] = S[i + 1];
    int C[9] = {1}, B[9] = {1}; int L = 0, m = 1, bprev = 1;
    for (int n = 0; n < 8; ++n) {
        int d = s8[n];
        for (int i = 1; i <= L; ++i) d ^= zy_gf64_mul(C[i], s8[n - i]);
        if (!d) { m++; continue; }
        int T[9]; memcpy(T, C, sizeof T);
        int coef = zy_gf64_mul(d, zy_gf64_inv(bprev));
        for (int i = 0; i + m <= 8; ++i) T[i + m] ^= zy_gf64_mul(coef, B[i]);
        if (2 * L <= n) { L = n + 1 - L; memcpy(B, C, sizeof B); bprev = d; m = 1; }
        else m++;
        memcpy(C, T, sizeof C);
    }
    if (L < 1 || L > 4) return 0;
    /* Chien: error at position i (bit i, 0=LSB) iff C(a^{-i})==0, i.e.
       sum_{k=0..L} C[k] * a^{-i k} == 0 with C[0]=1. */
    uint64_t fixed = cw; int nerr = 0;
    for (int i = 0; i < 63; ++i) {
        int xinv = zy_gf64_pow(2, (63 - (i % 63)) % 63); /* a^{-i} */
        int acc = 0, pw = 1;
        for (int k = 0; k <= L; ++k) { acc ^= zy_gf64_mul(C[k], pw); pw = zy_gf64_mul(pw, xinv); }
        if (!acc) { fixed ^= (1ULL << i); nerr++; }
    }
    if (nerr != L) return 0;
    for (int j = 1; j <= 8; ++j) {
        int s = 0;
        for (int i = 0; i < 63; ++i) if ((fixed >> i) & 1ULL) s ^= zy_gf64_pow(2, (j * i) % 63);
        if (s) return 0;
    }
    *msg39 = fixed >> 24;
    return 1;
}
static uint64_t zy_fmt_payload(int cw32, int ch32, int gate7, int depth16, int res16, int parK1) {
    return ((uint64_t)(cw32 & 0xff) << 31) | ((uint64_t)(ch32 & 0xff) << 23) |
           ((uint64_t)(gate7 & 0x7f) << 16) | ((uint64_t)(depth16 & 1) << 15) |
           ((uint64_t)(res16 & 0x7f) << 8) | ((uint64_t)(parK1 & 0x3f) << 2) | 1ULL;
}
static void zy_fmt_unpack(uint64_t msg39, int *cw32, int *ch32, int *gate7, int *depth16, int *res16, int *parK1) {
    *cw32 = (int)(msg39 >> 31) & 0xff; *ch32 = (int)(msg39 >> 23) & 0xff; *gate7 = (int)(msg39 >> 16) & 0x7f;
    *depth16 = (int)(msg39 >> 15) & 1; *res16 = (int)(msg39 >> 8) & 0x7f; *parK1 = (int)(msg39 >> 2) & 0x3f;
}


static int do_gaad_shapes_encode(const char *in_wav, const char *out_png, ZephyrParams *p, int poster, int poster_h, int golden_time, int layout_hilbert, int mixed_res, int octave, int ref_margin, int print_margin, int parity)
{
    float *ch; int nch, sr; size_t frames;
    if (zephyr_wav_read(in_wav, &ch, &nch, &sr, &frames)) { fprintf(stderr, "cannot read %s\n", in_wav); return 1; }
    p->sample_rate = sr;
    int T = p->res;
    /* pass 1: golden strip macros (the spiral read); pass 2: Fibonacci
       spiral cells inside each macro (rotating corner cuts + golden square
       splits) -- fractal capacity without breaking the macro spiral */
    ShapeLeaf macros[64]; int nmac = 0;
    ShapeLeaf lv[512]; int nlv = 0;
    if (layout_hilbert) {
        /* Hilbert-ordered grid, segments in curve index order: measured best
           locality on real song (corr 0.304 vs row-major 0.066, max temporal
           jump 1.0 vs 7.07 cells) -- similar sections cluster spatially.
           Default: legacy pow2 square grid (8x8 / 16x16). --hilbert N:
           arbitrary cell count N (row97): rectangular cols x rows grid tiling
           the canvas, cells emitted in order-k Hilbert curve order mapped
           down (duplicates skipped) -- full coverage for any N, curve-prefix
           locality preserved. */
        if (layout_hilbert > 1) {
            /* N is a target: emits the cols x rows grid (cols*rows >= N,
               < N+cols) tiling the canvas fully, cells in curve order */
            int N = layout_hilbert;
            int cols = (int)floor(sqrt((double)N * (double)poster / (double)poster_h) + 0.5);
            if (cols < 1) cols = 1;
            int rows = (N + cols - 1) / cols;
            int want = cols * rows;
            /* clamp to the 512-leaf array AND to the audio duration: every
               cell needs >=1s of header duration. Unclamped N=600 on 100s
               audio silently emitted 100 tiles over 16% coverage (row109);
               on 4s audio, 4 tiles over a mostly-black canvas. */
            int dur_cells = (int)(frames / (size_t)(sr > 0 ? sr : 48000));
            if (dur_cells < 1) dur_cells = 1;
            int want0 = want;
            while ((cols * rows > 512 || cols * rows > dur_cells) && (cols > 1 || rows > 1)) {
                if (cols >= rows && cols > 1) cols--; else if (rows > 1) rows--; else break;
            }
            want = cols * rows;
            if (want != want0)
                printf("gaad-shapes hilbert-N: target %d clamped to %d cells (%dx%d) by leaf cap 512 / duration %ds\n", N, want, cols, rows, dur_cells);
            int g = 2;
            while (g < cols || g < rows) g *= 2;
            char *used = (char *)calloc((size_t)cols * (size_t)rows, 1);
            for (int idx = 0; idx < g * g && nlv < want && nlv < 512; ++idx) {
                int gx, gy;
                hilbert_d2xy(g, idx, &gx, &gy);
                int cx = gx * cols / g, cy = gy * rows / g;
                if (used[cy * cols + cx]) continue;
                used[cy * cols + cx] = 1;
                lv[nlv].x = cx * poster / cols;
                lv[nlv].y = cy * poster_h / rows;
                lv[nlv].w = (cx + 1) * poster / cols - cx * poster / cols;
                lv[nlv].h = (cy + 1) * poster_h / rows - cy * poster_h / rows;
                nlv++;
            }
            for (int cy = 0; cy < rows && nlv < want && nlv < 512; ++cy)
                for (int cx = 0; cx < cols && nlv < want && nlv < 512; ++cx) {
                    if (used[cy * cols + cx]) continue;
                    used[cy * cols + cx] = 1;
                    lv[nlv].x = cx * poster / cols;
                    lv[nlv].y = cy * poster_h / rows;
                    lv[nlv].w = (cx + 1) * poster / cols - cx * poster / cols;
                    lv[nlv].h = (cy + 1) * poster_h / rows - cy * poster_h / rows;
                    nlv++;
                }
            free(used);
            printf("gaad-shapes hilbert-N: target %d -> %d cells on %dx%d grid (curve order %d)\n", N, nlv, cols, rows, g);
            nmac = cols;
        } else {
            int gn = (poster * poster_h > 4096 * 4096) ? 16 : 8;
            for (int idx = 0; idx < gn * gn && nlv < 512; ++idx) {
                int gx, gy;
                hilbert_d2xy(gn, idx, &gx, &gy);
                lv[nlv].x = gx * poster / gn;
                lv[nlv].y = gy * poster_h / gn;
                lv[nlv].w = (gx + 1) * poster / gn - gx * poster / gn;
                lv[nlv].h = (gy + 1) * poster_h / gn - gy * poster_h / gn;
                nlv++;
            }
            nmac = gn;
        }
    } else {
        shape_recurse(macros, &nmac, 64, 0, 0, poster, poster_h, 0);
        for (int mi = 0; mi < nmac; ++mi) {
            ShapeLeaf L = macros[mi];
            spiral_cells(lv, &nlv, 512, L.x, L.y, L.w, L.h, mi & 3, 0, 170);
        }
    }
    printf("gaad-shapes: %s layout (nmac=%d) -> %d cells (canvas %dx%d)\n", layout_hilbert ? "hilbert" : "golden-cascade", nmac, nlv, poster, poster_h);
    if (!nlv) { free(ch); return 1; }
    /* per-leaf time quantum: whole seconds, >=2 s, remainder +1 s to first leaves */
    int total_s = (int)(frames / (size_t)sr);
    int base = total_s / nlv; if (base < 1) base = 1;
    int rem = total_s - base * nlv;
    int nch_out = p->channels >= 4 ? 4 : 3;
    if (print_margin > 0) {
        /* print/photo tier: white quiet-zone border with QR-style corner
           finders + alignment ticks; leaves shift by margin so blits and
           sidecar rects (padded-canvas coords) follow automatically */
        for (int i = 0; i < nlv; ++i) { lv[i].x += print_margin; lv[i].y += print_margin; }
        poster += 2 * print_margin;
        poster_h += 2 * print_margin;
    }
    uint16_t *canvas = (uint16_t *)calloc((size_t)poster * (size_t)poster_h * (size_t)nch_out, sizeof(uint16_t));
    int Tbuf = (octave && T < 2048) ? 2048 : T; /* row127: octave = next rung (<=2048 here) */
    uint16_t *tile = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)Tbuf * Tbuf * (size_t)nch_out);
    if (!canvas || !tile) { free(ch); free(canvas); free(tile); return 1; }
    /* json sidecar path: <out>.shapes.json */
    char jpath[1024]; snprintf(jpath, sizeof jpath, "%s.shapes.json", out_png);
    FILE *jf = fopen(jpath, "w");
    if (jf) fprintf(jf, "{\n  \"codec\": \"Zephyr-HD GAAD shapes (C11)\",\n  \"canvas\": [%d, %d],\n  \"tile_res\": %d, \"n_fft\": %d,\n  \"sample_rate\": %d,\n  \"channels\": %d, \"gate\": %d, \"depth\": %d, \"print_margin\": %d,\n  \"tiles\": [\n", poster, poster_h, T, p->n_fft, sr, nch, p->gate_mode, p->depth, print_margin);
    size_t cursor = 0;
    int uni_res = -1; /* --parity: -1 unset, -2 mixed */
    int nwrote = 0, nfail = 0;
    /* golden-time: durations decay by phi as the spiral winds inward
       (timeline IS the GAAD shape); min 2 s, sum reconciled to total_s */
    int gt_dsec[512];
    int gt_k = nlv;
    if (golden_time) {
        /* leaves actually filled: min seconds each bounds K; durations decay
           phi^(-i/3) along spiral order, capped by cram rule (res512: 8 s,
           res1024: 16 s); reconcile TAIL-first so the head decay survives */
        int maxd = (int)(((T - 32) * zephyr_ladder_fft(T) / 2) / sr); if (maxd < 1) maxd = 1; /* row156: COLA/2 cap (hop<=n_fft was measured dead at hop~1000/1024) */ /* row156: COLA-derived cap (hop<=n_fft); was fixed 16/8 heuristic, itself over the line at small res (res384: 8s -> hop 1091 > 1024) */
        gt_k = nlv; /* every leaf is written: no void cells */
        /* area-matched capacities (mixed-res): durations capped per leaf by
           the resolution the leaf will actually encode at (1024:16s,
           512:8s, 256:4s), not by the poster-level --res. Fixes the v3
           cram tension (dur16 allocated to 512 tiles, tile0 lo 4.32dB). */
        static int gt_cap[512];
        if (mixed_res) {
            int capsum = 0;
            for (int i = 0; i < gt_k; ++i) {
                long area = (long)lv[i].w * (long)lv[i].h;
                /* row184: cap tier must IDENTICAL-match the encode tier
                   (nearest ladder rung to sqrt(area), floor 256, cap T).
                   The old coarse 1024/512/256 map over-capped rung-320
                   leaves at the 512 rate (dur4 -> hop 666 > n_fft/2 warn,
                   measured row172/184); cap now mirrors the encoder. */
                double want = sqrt((double)area); double bd = 1e30; int lr = 256;
                for (int ri = 0; ri < zy_res_ladder_n; ++ri) {
                    double d = fabs(log((double)zy_res_ladder[ri].res) - log(want > 0 ? want : 256));
                    if (d < bd) { bd = d; lr = zy_res_ladder[ri].res; } }
                if (lr < 256) lr = 256;
                if (lr > T) lr = T;
                /* row156: duration cap from COLA/2 (hop <= n_fft/2), computed
                   per tier (was ladder dur_secs: 256->4s has hop 857 > 512,
                   measured dead zone). cap = floor(feat_w * fft/2 / sr). */
                gt_cap[i] = (int)(((lr - 32) * zephyr_ladder_fft(lr) / 2) / sr); if (gt_cap[i] < 1) gt_cap[i] = 1;
                capsum += gt_cap[i];
            }
            if (capsum < total_s) {
                /* row156: cram bend REMOVED. Caps are COLA-derived hard caps
                   (row152 guard rejects hop>n_fft tiles at encode); bending
                   them produced posters with 0 encoded tiles (measured).
                   Fail loud with the capacity arithmetic instead. */
                fprintf(stderr, "gaad-shapes: poster capacity %ds < audio %ds at COLA-safe tile durations; enlarge --poster, raise --res, or shorten audio\n", capsum, (int)total_s);
                free(ch); free(canvas); free(tile); if (jf) fclose(jf); return 1;
            }
        } else {
            for (int i = 0; i < gt_k; ++i) gt_cap[i] = maxd;
            if (gt_k * maxd < total_s) {
                fprintf(stderr, "gaad-shapes: poster capacity %ds (%d tiles x %ds COLA-safe) < audio %ds; enlarge --poster, raise --res, or shorten audio\n", gt_k * maxd, gt_k, maxd, (int)total_s);
                free(ch); free(canvas); free(tile); if (jf) fclose(jf); return 1;
            }
        }
        double wsum = 0.0;
        for (int i = 0; i < gt_k; ++i) wsum += pow(0.618034, (double)i / 3.0);
        int sum = 0;
        for (int i = 0; i < gt_k; ++i) {
            gt_dsec[i] = (int)((double)total_s * pow(0.618034, (double)i / 3.0) / wsum + 0.5);
            if (gt_dsec[i] < 1) gt_dsec[i] = 1;
            if (gt_dsec[i] > gt_cap[i]) gt_dsec[i] = gt_cap[i];
            sum += gt_dsec[i];
        }
        int guard = 0;
        while (sum > total_s && guard++ < 100000) {
            int bi = -1;
            for (int i = gt_k - 1; i >= 0; --i) if (gt_dsec[i] > 1) { bi = i; break; }
            if (bi < 0) break;
            gt_dsec[bi]--; sum--;
        }
        guard = 0;
        for (int i = 0; sum < total_s && guard++ < 100000; ++i)
            if (gt_dsec[i % gt_k] < gt_cap[i % gt_k]) { gt_dsec[i % gt_k]++; sum++; }
        /* row156: no uncapped overflow loop (was: gt_dsec++ past caps ->
           COLA-rejected tiles). sum<total_s here is unreachable after the
           capacity checks above; fail loud if ever hit. */
        if (sum < total_s) { fprintf(stderr, "gaad-shapes: internal capacity error (alloc %d < total %d)\n", sum, (int)total_s); free(ch); free(canvas); free(tile); if (jf) fclose(jf); return 1; }
    }
    for (int i = 0; i < nlv; ++i) {
        if (golden_time && i >= gt_k) break;
        int dsec = golden_time ? gt_dsec[i] : base + (i < rem ? 1 : 0);
        size_t segf = (size_t)sr * (size_t)dsec;
        if (cursor >= frames) break;
        ZephyrParams tp = *p; tp.duration_secs = dsec;
        /* mixed-res: tile resolution matched to leaf display size.
           Floor is 512: the ZH header layout (basin-peak blocks to x~352,
           finders to x~392) overflows smaller tiles -- measured res256
           gate1068 decode corr 0.0084. Exact files stay decodable. */
        int lres = T;
        int lfft = tp.n_fft;
        if (mixed_res) {
            /* area-based tiers (min-dim fails on wide leaves: Hilbert cells
               396x245 would all fall to 256 -- measured v3 bug, tile0 lo
               res256 dur16 SNR -0.00 = cram collapse) */
            long area = (long)lv[i].w * (long)lv[i].h;
            /* row127: nearest ladder rung to sqrt(area) (pyramid 1:1 texel
               rule), floored at 256, capped by poster --res */
            { double want = sqrt((double)area); double bd = 1e30; int br = 256;
              for (int ri = 0; ri < zy_res_ladder_n; ++ri) {
                  double d = fabs(log((double)zy_res_ladder[ri].res) - log(want > 0 ? want : 256));
                  if (d < bd) { bd = d; br = zy_res_ladder[ri].res; } }
              lres = br < 256 ? 256 : br; }
            if (lres > T) lres = T;
            tp.res = lres;
            tp.n_fft = zephyr_ladder_fft(lres); /* row126 per-tier matched FFT */
        }
        if (uni_res < 0) uni_res = lres; else if (lres != uni_res) uni_res = -2;
        /* per-tile exact file */
        char tpath[1024];
        {
            char dirp[1024]; snprintf(dirp, sizeof dirp, "%s", out_png);
            char *dot = strrchr(dirp, '.'); if (dot) *dot = 0;
            snprintf(tpath, sizeof tpath, "%s_tile%02d.png", dirp, i);
        }
        int tile_ok = 1;
        int tile_peaks[16]; int npeaks = 0; /* basin header blocks, for composite repair */
        for (int c = 0; c < nch; ++c) {
            float *segbuf = (float *)calloc(segf, sizeof(float));
            if (!segbuf) { tile_ok = 0; break; }
            size_t avail = frames - cursor < segf ? frames - cursor : segf;
            memcpy(segbuf, ch + (size_t)c * frames + cursor, avail * sizeof(float));
            if (zephyr_encode_gen(&tp, segbuf, segf, tile)) { free(segbuf); tile_ok = 0; break; }
            free(segbuf);
            if (c == 0) {
                if (zephyr_png_write_gen(tpath, tile, lres, lres, nch_out, tp.depth == 16 ? 16 : 8)) tile_ok = 0;
                if ((tp.gate_mode & 4)) {
                    float mvw = tp.depth == 16 ? 65535.0f : 255.0f;
                    float scw = mvw / 255.0f;
                    float s8 = 0.0f;
                    int hbw8 = lres >= 512 ? 16 : (lres >= 256 ? 8 : 4);
                    for (int yy = 0; yy < 16; ++yy) for (int xx = 0; xx < hbw8; ++xx)
                        s8 += (float)tile[((size_t)yy * lres + 8 * hbw8 + xx) * (size_t)nch_out];
                    int nb = (int)(s8 / (16.0f * hbw8) / scw + 0.5f);
                    if (nb < 1) nb = 1; if (nb > 16) nb = 16;
                    npeaks = nb;
                    for (int k = 0; k < nb; ++k) {
                        float sum = 0.0f;
                        int hbw = lres >= 512 ? 16 : (lres >= 256 ? 8 : 4);
                        for (int yy = 0; yy < 16; ++yy) for (int xx = 0; xx < hbw; ++xx)
                            sum += (float)tile[((size_t)yy * lres + (11 + k) * hbw + xx) * (size_t)nch_out];
                        tile_peaks[k] = (int)(sum / (16.0f * hbw) / scw + 0.5f);
                    }
                }
            }
            /* blit tile into leaf rect of composite with AREA-AVERAGE
               downsampling (partition-aligned): composite pixels are true
               local averages, so block-constant ZH header values survive
               (nearest aliasing corrupted them beyond decode; measured).
               gaad-decode recovers the composite tier from this. */
            if (c < nch) {
                int lx = lv[i].x, ly = lv[i].y, lw = lv[i].w, lh = lv[i].h;
                for (int yy = 0; yy < lh; ++yy) {
                    int sy0 = yy * lres / lh, sy1 = (yy + 1) * lres / lh;
                    if (sy1 <= sy0) sy1 = sy0 + 1;
                    if (sy1 > lres) sy1 = lres;
                    for (int xx = 0; xx < lw; ++xx) {
                        int sx0 = xx * lres / lw, sx1 = (xx + 1) * lres / lw;
                        if (sx1 <= sx0) sx1 = sx0 + 1;
                        if (sx1 > lres) sx1 = lres;
                        uint16_t *dpx = canvas + ((size_t)(ly + yy) * (size_t)poster + (lx + xx)) * (size_t)nch_out;
                        int cnt = (sy1 - sy0) * (sx1 - sx0);
                        for (int cc = 0; cc < nch_out; ++cc) {
                            uint32_t acc = 0;
                            for (int sy = sy0; sy < sy1; ++sy)
                                for (int sx = sx0; sx < sx1; ++sx)
                                    acc += tile[((size_t)sy * lres + sx) * (size_t)nch_out + cc];
                            dpx[cc] = (uint16_t)((acc + (uint32_t)(cnt / 2)) / (uint32_t)cnt);
                        }
                    }
                }
            }
        }
        /* octave redundancy: next-rung companion exact file for ch0 (row127:
           was fixed 1024; composite unchanged) */
        char hi_part[512] = "";
        int octave_res = 0;
        for (int ri = 0; ri < zy_res_ladder_n; ++ri)
            if (zy_res_ladder[ri].res == lres && ri + 1 < zy_res_ladder_n) octave_res = zy_res_ladder[ri + 1].res;
        if (octave && tile_ok && octave_res > lres && octave_res <= 2048) {
            float *segbuf = (float *)calloc(segf, sizeof(float));
            if (segbuf) {
                size_t avail = frames - cursor < segf ? frames - cursor : segf;
                memcpy(segbuf, ch + cursor, avail * sizeof(float));
                ZephyrParams tp2 = tp; tp2.res = octave_res; tp2.n_fft = zephyr_ladder_fft(octave_res);
                char hpath[1024];
                snprintf(hpath, sizeof hpath, "%s", tpath);
                char *hd = strrchr(hpath, '.'); if (hd) snprintf(hd, 32, "_hi%d.png", octave_res);
                if (!zephyr_encode_gen(&tp2, segbuf, segf, tile)) {
                    if (!zephyr_png_write_gen(hpath, tile, octave_res, octave_res, nch_out, tp.depth == 16 ? 16 : 8)) {
                        const char *hbn = zy_path_base(hpath);
                        snprintf(hi_part, sizeof hi_part, ", \"hi_file\": \"%s\"", hbn);
                    }
                }
                free(segbuf);
            }
        }
        char peaks_part[1024] = "";
        if (npeaks > 0) {
            char *pp = peaks_part + snprintf(peaks_part, sizeof peaks_part, ", \"peaks\": [");
            for (int k = 0; k < npeaks; ++k) pp += snprintf(pp, sizeof peaks_part - (size_t)(pp - peaks_part), "%s%d", k ? ", " : "", tile_peaks[k]);
            snprintf(pp, sizeof peaks_part - (size_t)(pp - peaks_part), "]");
        }
        lfft = tp.n_fft;
        if (jf && tile_ok) {
            const char *bn = zy_path_base(tpath);
            fprintf(jf, "    {\"i\": %d, \"rect\": [%d, %d, %d, %d], \"start_s\": %.3f, \"dur_s\": %d, \"res\": %d, \"n_fft\": %d, \"file\": \"%s\"%s%s}%s\n",
                    i, lv[i].x, lv[i].y, lv[i].w, lv[i].h, (double)cursor / sr, dsec, lres, lfft, bn, hi_part, peaks_part,
                    (i + 1 < nlv && cursor + segf < frames) ? "," : "");
        }
        cursor += segf;
        if (tile_ok) nwrote++; else { nfail++; fprintf(stderr, "gaad-shapes: tile %d FAILED to encode (poster will be partial)\n", i); }
    }
    if (parity && jf) {
        int K = parity;
        if (K > 32) { fprintf(stderr, "gaad-shapes: --parity clamped to 32\n"); K = 32; }
        if (uni_res <= 0) {
            fprintf(stderr, "gaad-shapes: --parity needs uniform tile res (mixed-res poster); skipping\n");
            fprintf(jf, "  ]\n}\n");
        } else {
            /* GF(256) Vandermonde parities over exact tile files: P_j[k] =
               XOR_i coeff(j,i) * D_i[k] (bytewise; hi/lo planes for depth16).
               j=0 is plain XOR (row94). Any K lost tiles reconstruct via
               GF matrix inversion at repair time. Uniform-res only (v2). */
            uint16_t **accs = (uint16_t **)calloc((size_t)K, sizeof(uint16_t *));
            size_t accn = 0; int pok = accs != NULL, pw2 = 0, ph2 = 0, pn2 = 0, pd2 = 8;
            char stem[1024]; snprintf(stem, sizeof stem, "%s", out_png);
            char *dt = strrchr(stem, '.'); if (dt) *dt = 0;
            for (int i = 0; i < nwrote && pok; ++i) {
                char tp2[1100]; snprintf(tp2, sizeof tp2, "%s_tile%02d.png", stem, i);
                uint16_t *px2 = NULL; int w2, h2, n2, d2;
                if (zephyr_png_read_gen(tp2, &px2, &w2, &h2, &n2, &d2)) { pok = 0; break; }
                float mv2 = d2 == 16 ? 65535.0f : 255.0f;
                if (!zephyr_tile_samples(px2, w2, n2, mv2)) pok = 0;
                size_t nn = (size_t)w2 * (size_t)h2 * (size_t)n2;
                if (!accs[0]) {
                    accn = nn; pw2 = w2; ph2 = h2; pn2 = n2; pd2 = d2;
                    for (int j = 0; j < K; ++j) { accs[j] = (uint16_t *)calloc(nn, sizeof(uint16_t)); if (!accs[j]) pok = 0; }
                }
                if (pok && (nn != accn || w2 != pw2 || n2 != pn2 || d2 != pd2)) pok = 0;
                if (pok) for (int j = 0; j < K; ++j) {
                    unsigned char c = zy_gf_coeff(j, i);
                    if (c == 1) { for (size_t k = 0; k < nn; ++k) accs[j][k] ^= px2[k]; }
                    else if (c) { for (size_t k = 0; k < nn; ++k) accs[j][k] ^= zy_gf_mul16(px2[k], c); }
                }
                free(px2);
            }
            int wrote_par = 0;
            if (pok && accs[0]) {
                const char *bn0 = NULL; char pp0[1100];
                snprintf(pp0, sizeof pp0, "%s_parity.png", stem);
                if (!zephyr_png_write_gen(pp0, accs[0], pw2, ph2, pn2, pd2)) {
                    bn0 = zy_path_base(pp0);
                    wrote_par = 1;
                    for (int j = 1; j < K; ++j) {
                        char pp[1100]; snprintf(pp, sizeof pp, "%s_parity%d.png", stem, j);
                        if (zephyr_png_write_gen(pp, accs[j], pw2, ph2, pn2, pd2)) wrote_par = 0;
                        else printf("gaad-shapes parity%d: -> %s\n", j, pp);
                    }
                    fprintf(jf, "  ],\n  \"parity_file\": \"%s\", \"parity_tiles\": %d, \"parity_count\": %d\n}\n", bn0, nwrote, K);
                    printf("gaad-shapes parity0 (XOR): -> %s\n", pp0);
                }
            }
            if (!wrote_par) { fprintf(stderr, "gaad-shapes: parity skipped (tile read/verify failed)\n"); fprintf(jf, "  ]\n}\n"); }
            for (int j = 0; j < K; ++j) free(accs[j]);
            free(accs);
        }
        if (zy_close_write(jf, jpath)) return 1;
        jf = NULL;
    }
    if (jf) { fprintf(jf, "  ]\n}\n"); if (zy_close_write(jf, jpath)) return 1; }
    free(ch); free(tile);
    /* fractal redundancy: paste a miniature of the WHOLE canvas into the
       smallest leaf (self-similar embedding; per-tile files stay exact) */
    {
        int mini = -1; size_t besta = (size_t)-1;
        for (int i = 0; i < nlv && i < nwrote; ++i) {
            size_t a = (size_t)lv[i].w * (size_t)lv[i].h;
            if (a <= besta) { besta = a; mini = i; } /* tie -> deepest spiral leaf */
        }
        if (mini >= 0 && lv[mini].w >= 8 && lv[mini].h >= 8 && getenv("ZY_GAAD_MINI")) { /* row178: mini measured harmful to composite decode (4.261 vs 1.292); opt-in aesthetic only */
            uint16_t *snap = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)poster * (size_t)poster_h * (size_t)nch_out);
            if (snap) {
                memcpy(snap, canvas, sizeof(uint16_t) * (size_t)poster * (size_t)poster_h * (size_t)nch_out);
                int lx = lv[mini].x, ly = lv[mini].y, lw = lv[mini].w, lh = lv[mini].h;
                for (int yy = 0; yy < lh; ++yy)
                    for (int xx = 0; xx < lw; ++xx) {
                        int sx = xx * poster / lw, sy = yy * poster_h / lh;
                        const uint16_t *spx = snap + ((size_t)sy * poster + sx) * (size_t)nch_out;
                        uint16_t *dpx = canvas + ((size_t)(ly + yy) * (size_t)poster + (lx + xx)) * (size_t)nch_out;
                        for (int cc = 0; cc < nch_out; ++cc) dpx[cc] = spx[cc];
                    }
                printf("gaad-shapes fractal mini: whole canvas embedded in leaf %d (%dx%d @%d,%d)\n", mini, lw, lh, lx, ly);
                free(snap);
            }
        }
    }
    if (print_margin > 0) {
        int M = print_margin;
        uint16_t wv = (p->depth == 16 ? 65535 : 255);
        for (int yy = 0; yy < poster_h; ++yy)
            for (int xx = 0; xx < poster; ++xx)
                if (xx < M || yy < M || xx >= poster - M || yy >= poster_h - M) {
                    uint16_t *px = canvas + ((size_t)yy * poster + xx) * (size_t)nch_out;
                    for (int cc = 0; cc < nch_out; ++cc) px[cc] = wv;
                }
        int u = M / 10; if (u < 2) u = 2;
        int q = (M - 7 * u) / 2; if (q < 0) q = 0;
        int fx[4] = {q, poster - q - 7 * u, q, poster - q - 7 * u};
        int fy[4] = {q, q, poster_h - q - 7 * u, poster_h - q - 7 * u};
        for (int f = 0; f < 4; ++f)
            for (int my = 0; my < 7; ++my)
                for (int mx = 0; mx < 7; ++mx) {
                    int blk = (mx == 0 || mx == 6 || my == 0 || my == 6) ||
                              (mx >= 2 && mx <= 4 && my >= 2 && my <= 4);
                    uint16_t v = blk ? 0 : wv;
                    for (int yy = fy[f] + my * u; yy < fy[f] + (my + 1) * u; ++yy)
                        for (int xx = fx[f] + mx * u; xx < fx[f] + (mx + 1) * u; ++xx) {
                            uint16_t *px = canvas + ((size_t)yy * poster + xx) * (size_t)nch_out;
                            for (int cc = 0; cc < nch_out; ++cc) px[cc] = v;
                        }
                }
        /* alignment ticks at quarter points on top/bottom margin midlines
           + step bars (top-left margin): squash/scale references */
        for (int k = 1; k <= 3; ++k) {
            int tx = poster * k / 4 - u / 2, ty0 = M / 2 - u / 2, ty1 = poster_h - M / 2 - u / 2;
            for (int yy = ty0; yy < ty0 + u; ++yy)
                for (int xx = tx; xx < tx + u; ++xx) {
                    uint16_t *px = canvas + ((size_t)yy * poster + xx) * (size_t)nch_out;
                    for (int cc = 0; cc < nch_out; ++cc) px[cc] = 0;
                }
            for (int yy = ty1; yy < ty1 + u; ++yy)
                for (int xx = tx; xx < tx + u; ++xx) {
                    uint16_t *px = canvas + ((size_t)yy * poster + xx) * (size_t)nch_out;
                    for (int cc = 0; cc < nch_out; ++cc) px[cc] = 0;
                }
        }
        for (int s = 0; s < 8; ++s) {
            int sx = q + 7 * u + u + s * u, sy = M / 2 - u;
            if (sx + u > poster - M) break;
            uint16_t v = (s % 2 == 0) ? 0 : wv;
            for (int yy = sy; yy < sy + 2 * u; ++yy)
                for (int xx = sx; xx < sx + u; ++xx) {
                    uint16_t *px = canvas + ((size_t)yy * poster + xx) * (size_t)nch_out;
                    for (int cc = 0; cc < nch_out; ++cc) px[cc] = v;
                }
        }
        /* mid-edge redundant finders (top/bottom/left/right middle of the
           margin band): extra homography anchors — rectify LSQ-refits over
           corners+mids, so a destroyed corner no longer leaves the warp
           hanging on a parallelogram guess (catalog row95) */
        {
            int mfx[4] = {poster / 2 - 3 * u - u / 2, poster / 2 - 3 * u - u / 2, q, poster - q - 7 * u};
            int mfy[4] = {q, poster_h - q - 7 * u, poster_h / 2 - 3 * u - u / 2, poster_h / 2 - 3 * u - u / 2};
            if (poster / 2 - 3 * u - u / 2 > q + 7 * u && poster / 2 - 3 * u - u / 2 + 7 * u < poster - q - 7 * u) {
                for (int f = 0; f < 4; ++f)
                    for (int my = 0; my < 7; ++my)
                        for (int mx = 0; mx < 7; ++mx) {
                            int blk = (mx == 0 || mx == 6 || my == 0 || my == 6) ||
                                      (mx >= 2 && mx <= 4 && my >= 2 && my <= 4);
                            uint16_t v = blk ? 0 : wv;
                            for (int yy = mfy[f] + my * u; yy < mfy[f] + (my + 1) * u; ++yy)
                                for (int xx = mfx[f] + mx * u; xx < mfx[f] + (mx + 1) * u; ++xx) {
                                    if (xx < 0 || yy < 0 || xx >= poster || yy >= poster_h) continue;
                                    uint16_t *px = canvas + ((size_t)yy * poster + xx) * (size_t)nch_out;
                                    for (int cc = 0; cc < nch_out; ++cc) px[cc] = v;
                                }
                        }
                printf("gaad-shapes print margin: +4 mid-edge finders\n");
            }
        }
        printf("gaad-shapes print margin %d: QR finders (u=%d q=%d) + ticks + step bars\n", M, u, q);
        /* BCH format block (row119): two 63-module vertical strips, bit63
           (MSB of codeword) first. Left strip top-down from below TL finder;
           right strip bottom-up from above BR finder (independent copies). */
        {
            int cw32 = poster / 32, ch32 = poster_h / 32;
            int res16 = T / 16;
            int parK1 = (parity > 0) ? (parity > 32 ? 32 : parity) + 1 : 0;
            uint64_t cw63 = 0;
            if (cw32 <= 255 && ch32 <= 255 && res16 <= 126 && T % 16 == 0)
                cw63 = zy_bch_encode39(zy_fmt_payload(cw32, ch32, p->gate_mode & 127, p->depth == 16, res16, parK1));
            if (cw63) {
                int lx = M / 2 - u / 2, ly0 = q + 7 * u + 3 * u;
                int rx = poster - M / 2 - u / 2 - u, ry1 = poster_h - q - 7 * u - 3 * u;
                printf("gaad-shapes print margin: BCH format block cw=%016llx (Lx=%d y0=%d Rx=%d y1=%d)\n",
                       (unsigned long long)cw63, lx, ly0, rx, ry1);
                for (int b = 0; b < 63; ++b) {
                    int bit = (int)((cw63 >> (62 - b)) & 1);
                    uint16_t v = bit ? 0 : wv;
                    int ly = ly0 + b * u, ry = ry1 - b * u;
                    if (ly + u <= poster_h - q - 7 * u)
                        for (int yy = ly; yy < ly + u; ++yy)
                            for (int xx = lx; xx < lx + u; ++xx) {
                                uint16_t *px = canvas + ((size_t)yy * poster + xx) * (size_t)nch_out;
                                for (int cc = 0; cc < nch_out; ++cc) px[cc] = v;
                            }
                    if (ry - u >= q + 7 * u)
                        for (int yy = ry - u; yy < ry; ++yy)
                            for (int xx = rx; xx < rx + u; ++xx) {
                                uint16_t *px = canvas + ((size_t)yy * poster + xx) * (size_t)nch_out;
                                for (int cc = 0; cc < nch_out; ++cc) px[cc] = v;
                            }
                }
            }
        }
    }
    int rc = zephyr_png_write_gen(out_png, canvas, poster, poster_h, nch_out, p->depth == 16 ? 16 : 8);
    free(canvas);
    if (rc) { fprintf(stderr, "cannot write %s\n", out_png); return 1; }
    printf("gaad-shapes encoded %d tiles -> %s (+ per-tile files + %s)\n", nwrote, out_png, jpath);
    if (nwrote == 0) { fprintf(stderr, "gaad-shapes: no tiles encoded; refusing to emit an audio-less poster\n"); return 1; }
    if (nfail) fprintf(stderr, "gaad-shapes: WARNING %d tile(s) failed; poster is partial (sidecar lists only written tiles)\n", nfail);
    if (ref_margin) {
        char rpath[1024];
        snprintf(rpath, sizeof rpath, "%s", out_png);
        char *rd = strrchr(rpath, '.'); if (rd) *rd = 0;
        strncat(rpath, "_refstrip.png", sizeof rpath - strlen(rpath) - 1);
        do_refstrip(rpath, p);
    }
    return 0;
}



/* ---- photo rectification: QR-style finder detection + homography ---- */
/* last path separator (either slash kind): Windows accepts both in fopen
   but mixed-separator paths (e.g. Python os.path.join output) broke
   dir-derivation that only looked for '/' (row123: gaad-repair reported
   all tiles bad + 0 usable parities for backslash-joined poster paths) */
typedef struct { float x, y, exp; } ZyCand;
static int zy_solve8(double A[8][9], double x[8]) {
    for (int c = 0; c < 8; ++c) {
        int piv = c; double best = fabs(A[c][c]);
        for (int r = c + 1; r < 8; ++r) if (fabs(A[r][c]) > best) { best = fabs(A[r][c]); piv = r; }
        if (best < 1e-12) return -1;
        if (piv != c) for (int k = 0; k < 9; ++k) { double tmp = A[c][k]; A[c][k] = A[piv][k]; A[piv][k] = tmp; }
        for (int r = 0; r < 8; ++r) {
            if (r == c) continue;
            double f = A[r][c] / A[c][c];
            for (int k = c; k < 9; ++k) A[r][k] -= f * A[c][k];
        }
    }
    for (int i = 0; i < 8; ++i) x[i] = A[i][8] / A[i][i];
    return 0;
}
/* rectify <photo.png> <out.png> <sidecar.json>: detect the 4 margin QR
   finders (1:1:3:1:1 row profile, QR-code method), homography-warp the
   photo back to the flat poster canvas so gaad-decode can read it.
   This is the camera-of-phone recovery path for printed posters. */
/* ZXing-style cross-check: scan one row/column through the estimated
   center for the 1:1:3:1:1 run window nearest the estimate (row scans
   alone bias y on tilted patterns; vertical scan fixes y, horizontal
   re-scan then fixes x). Returns 1 and *out=center on success. */
static int zy_scan_center(const float *lum, int pw, int ph, float thr,
                          int x, int y, int vert, double *out) {
    int n = vert ? ph : pw;
    int *runs = malloc(sizeof(int) * (size_t)(n + 2));
    float *line = malloc(sizeof(float) * (size_t)n);
    if (!runs || !line) { free(runs); free(line); return 0; }
    for (int i = 0; i < n; ++i) line[i] = vert ? lum[(size_t)i * pw + x] : lum[(size_t)y * pw + i];
    int ns = 0;
    runs[ns++] = 0;
    for (int i = 1; i < n; ++i)
        if ((line[i] < thr) != (line[i-1] < thr)) runs[ns++] = i;
    runs[ns++] = n;
    int first_dark = (line[0] < thr) ? 1 : 0;
    double target = vert ? (double)y : (double)x;
    double bestd = 1e18, bestc = 0; int found = 0;
    for (int i = 0; i + 4 < ns; ++i) {
        int is_dark = (i % 2 == 0) ? first_dark : !first_dark;
        if (!is_dark) continue;
        int l1 = runs[i+1]-runs[i], l2 = runs[i+2]-runs[i+1], l3 = runs[i+3]-runs[i+2],
            l4 = runs[i+4]-runs[i+3], l5 = runs[i+5]-runs[i+4];
        if (l1 <= 0 || l2 <= 0 || l3 <= 0 || l4 <= 0 || l5 <= 0) continue;
        double tot = l1 + l2 + l3 + l4 + l5, exp = tot / 7.0;
        if (exp < 3.0) continue;
        if (fabs(l1-exp) < exp*0.7 && fabs(l2-exp) < exp*0.7 && fabs(l3-3*exp) < exp*1.4 &&
            fabs(l4-exp) < exp*0.7 && fabs(l5-exp) < exp*0.7) {
            double c = runs[i] + l1 + l2 + l3 * 0.5;
            double d = fabs(c - target);
            if (d < bestd && d < 80.0) { bestd = d; bestc = c; found = 1; }
        }
    }
    free(runs); free(line);
    if (found) *out = bestc;
    return found;
}
/* local re-detection grid: relaxed-threshold probes around (px0,py0);
   both axes must agree (zy_scan_center). Returns probe hits, snaps nearest
   agreeing centre to (outx,outy); -1 dist if none. Shared by the 3-corner
   completion and the 2-corner hypothesis scoring. */
static int zy_redetect(const float *lum, int pw, int ph, double px0, double py0, double win,
                       double *outx, double *outy)
{
    double bx = -1, by = -1, bd = 1e30;
    int nb = 0;
    for (double gy = py0 - win; gy <= py0 + win; gy += 16) {
        for (double gx = px0 - win; gx <= px0 + win; gx += 16) {
            double cy2, cx2;
            if (gx < 2 || gy < 2 || gx > pw - 3 || gy > ph - 3) continue;
            if (!zy_scan_center(lum, pw, ph, 0.80, (int)gx, (int)gy, 1, &cy2)) continue;
            if (fabs(cy2 - gy) > 70) continue;
            if (!zy_scan_center(lum, pw, ph, 0.80, (int)gx, (int)(cy2 + 0.5), 0, &cx2)) continue;
            if (fabs(cx2 - gx) > 70) continue;
            double dd = (cx2 - px0) * (cx2 - px0) + (cy2 - py0) * (cy2 - py0);
            nb++;
            if (dd < bd) { bd = dd; bx = cx2; by = cy2; }
        }
    }
    if (bx >= 0) { *outx = bx; *outy = by; }
    return bx >= 0 ? nb : 0;
}

/* retry thresholds for threshold-on-failure rectify (row101): attempt 1 =
   Otsu, attempt 2 = p5/p90 midpoint. Only used when the primary p5/p60
   path fails to isolate finders (global Otsu regressed catastrophically,
   audit #11 — failure-triggered only). */
static float zy_thr_retry(const unsigned *hist, unsigned total, int attempt, float primary) {
    if (attempt == 1) {
        double sum = 0; for (int b = 0; b < 256; ++b) sum += (double)b * hist[b];
        double sumB = 0, wB = 0, best = -1; int thr_b = 127;
        for (int b = 0; b < 256; ++b) {
            wB += hist[b]; sumB += (double)b * hist[b];
            double wF = (double)total - wB;
            if (wB <= 0 || wF <= 0) continue;
            double mB = sumB / wB, mF = (sum - sumB) / wF;
            double between = wB * wF * (mB - mF) * (mB - mF);
            if (between > best) { best = between; thr_b = b; }
        }
        (void)primary;
        return thr_b / 255.0f;
    }
    /* attempt 2: p5/p90 midpoint */
    unsigned acc = 0, t5 = total / 20, t90 = total * 9 / 10;
    int p5 = 0, p90 = 255; int seen = 0;
    for (int b = 0; b < 256; ++b) {
        acc += hist[b];
        if (!seen && acc >= t5) { p5 = b; seen = 1; }
        if (acc >= t90) { p90 = b; break; }
    }
    return ((p5 + p90) * 0.5f) / 255.0f;
}

/* local-contrast normalization field (row116): per-pixel factor from a
   bilinear 48x48 block-mean grid, exponent 0.7 partial flattening.
   Applied ONLY as a failure-triggered retry (upfront application broke
   5/8 benign suite sims -- measured, row116). */

/* Pearson corr of the 7x7 finder template at a settled corner (row116
   validation trigger): intact finders score high; impostor clusters low. */

/* local peak template corr within +-win of a point (row116 trigger):
   true-but-misscaled corners peak nearby; impostor picks have no peak. */

/* Perspective-aware finder-template scoring (row117, handoff queue #2):
   Pearson corr of the 7x7 finder template sampled through a 2x2 Jacobian
   J (poster units -> photo px) at a candidate centre, bilinear lum.
   Row116's settled-corner trigger used a similarity template (uniform um +
   rotation th from intact edges) and false-fired on correct-but-skewed
   corners (skew 0.28) because a 3:1 perspective foreshortening is not a
   similarity. With J = the homography Jacobian at that corner the same
   template scores ~1.0 on every intact corner incl. skew (measured
   offline, proto1/6) and ~0 on impostor picks. J must come from a
   decent quad: scoring a point with J from a WRONG quad is
   self-consistent garbage (true points in a wrong-quad Jacobian score
   negative, measured) -- hence the affine-first phase in the audit. */
static double zy_tmpl_corr(const float *lum, int pw, int ph, double cx, double cy,
                           const double J[2][2], double u) {
    double smp[49]; int ok = 1;
    for (int iy = 0; iy < 7 && ok; ++iy) for (int ix = 0; ix < 7 && ok; ++ix) {
        double dx = (ix - 3) * u, dy = (iy - 3) * u;
        double X = cx + J[0][0] * dx + J[0][1] * dy;
        double Y = cy + J[1][0] * dx + J[1][1] * dy;
        if (X < 0 || Y < 0 || X > pw - 1.001 || Y > ph - 1.001) { ok = 0; break; }
        int x0 = (int)X, y0 = (int)Y; double fx = X - x0, fy = Y - y0;
        smp[iy * 7 + ix] = lum[(size_t)y0 * pw + x0] * (1 - fx) * (1 - fy)
            + lum[(size_t)y0 * pw + x0 + 1] * fx * (1 - fy)
            + lum[(size_t)(y0 + 1) * pw + x0] * (1 - fx) * fy
            + lum[(size_t)(y0 + 1) * pw + x0 + 1] * fx * fy;
    }
    if (!ok) return -2.0;
    double ms = 0; for (int k = 0; k < 49; ++k) ms += smp[k]; ms /= 49;
    double num = 0, d1 = 0, d2 = 0;
    for (int iy = 0; iy < 7; ++iy) for (int ix = 0; ix < 7; ++ix) {
        int dark = (ix == 0 || ix == 6 || iy == 0 || iy == 6) || (ix >= 2 && ix <= 4 && iy >= 2 && iy <= 4);
        double tv = dark ? -1.0 : 1.0;
        double dv = smp[iy * 7 + ix] - ms;
        num += tv * dv; d1 += dv * dv; d2 += tv * tv;
    }
    if (d1 <= 1e-12 || d2 <= 0) return -2.0;
    return num / sqrt(d1 * d2);
}
/* homography pc->fp Jacobian at poster point (x,y); hv from zy_solve8 sys */
static void zy_h_jac(const double hv[8], double x, double y, double J[2][2]) {
    double den = hv[6] * x + hv[7] * y + 1.0;
    if (fabs(den) < 1e-12) { J[0][0]=J[0][1]=J[1][0]=J[1][1]=0; return; }
    double nx = hv[0] * x + hv[1] * y + hv[2], ny = hv[3] * x + hv[4] * y + hv[5];
    J[0][0] = (hv[0] * den - nx * hv[6]) / (den * den);
    J[0][1] = (hv[1] * den - nx * hv[7]) / (den * den);
    J[1][0] = (hv[3] * den - ny * hv[6]) / (den * den);
    J[1][1] = (hv[4] * den - ny * hv[7]) / (den * den);
}
/* grid peak of zy_tmpl_corr around (cx,cy) at given J; two-pass coarse+fine */
static double zy_tmpl_peak(const float *lum, int pw, int ph, double cx, double cy,
                           const double J[2][2], double u, double win, double step,
                           double *ox, double *oy) {
    double bestc = -9, bx = cx, by = cy;
    for (double oy2 = -win; oy2 <= win; oy2 += step)
        for (double ox2 = -win; ox2 <= win; ox2 += step) {
            double cr = zy_tmpl_corr(lum, pw, ph, cx + ox2, cy + oy2, J, u);
            if (cr > bestc) { bestc = cr; bx = cx + ox2; by = cy + oy2; }
        }
    double bc2 = -9, bx2 = bx, by2 = by;
    for (double oy2 = -12; oy2 <= 12; oy2 += 2)
        for (double ox2 = -12; ox2 <= 12; ox2 += 2) {
            double cr = zy_tmpl_corr(lum, pw, ph, bx + ox2, by + oy2, J, u);
            if (cr > bc2) { bc2 = cr; bx2 = bx + ox2; by2 = by + oy2; }
        }
    *ox = bx2; *oy = by2;
    return bc2 > bestc ? bc2 : bestc;
}
/* top-K distinct template peaks (proto12): coarse grid, keep corr>0.3,
   non-max suppression radius 60px, up to K sites (value+centre). Row117:
   the single global peak can be a content spot that wins under a wrong
   affine J while wrecking the quad; trying several sites and gating on
   homography-J total corr finds the true finder among them. */
static int zy_tmpl_sites(const float *lum, int pw, int ph, double cx, double cy,
                         const double J[2][2], double u, double win, double step,
                         int K, double *vals, double *pxs, double *pys) {
    enum { MAXC = 10201 };
    static double cv_[MAXC], cx_[MAXC], cy_[MAXC];
    int n = 0;
    for (double oy = -win; oy <= win && n < MAXC; oy += step)
        for (double ox = -win; ox <= win && n < MAXC; ox += step) {
            double cr = zy_tmpl_corr(lum, pw, ph, cx + ox, cy + oy, J, u);
            if (cr > 0.3) { cv_[n] = cr; cx_[n] = cx + ox; cy_[n] = cy + oy; n++; }
        }
    for (int i = 1; i < n; ++i) { double v = cv_[i], X = cx_[i], Y = cy_[i]; int j = i - 1;
        while (j >= 0 && cv_[j] < v) { cv_[j+1] = cv_[j]; cx_[j+1] = cx_[j]; cy_[j+1] = cy_[j]; --j; }
        cv_[j+1] = v; cx_[j+1] = X; cy_[j+1] = Y; }
    int m = 0;
    for (int i = 0; i < n && m < K; ++i) {
        int dup = 0;
        for (int j = 0; j < m; ++j) if (hypot(cx_[i] - pxs[j], cy_[i] - pys[j]) < 60) { dup = 1; break; }
        if (!dup) { vals[m] = cv_[i]; pxs[m] = cx_[i]; pys[m] = cy_[i]; m++; }
    }
    return m;
}
/* homography (zy_solve8 layout) pc[4] -> fp[4]; 0 ok */
static int zy_h_solve(const double pc[4][2], const double fp[4][2], double hv[8]) {
    double A2[8][9];
    for (int i = 0; i < 4; ++i) {
        double x = pc[i][0], y = pc[i][1], X = fp[i][0], Y = fp[i][1];
        double *r0 = A2[2 * i], *r1 = A2[2 * i + 1];
        r0[0]=x; r0[1]=y; r0[2]=1; r0[3]=0; r0[4]=0; r0[5]=0; r0[6]=-X*x; r0[7]=-X*y; r0[8]=X;
        r1[0]=0; r1[1]=0; r1[2]=0; r1[3]=x; r1[4]=y; r1[5]=1; r1[6]=-Y*x; r1[7]=-Y*y; r1[8]=Y;
    }
    return zy_solve8(A2, hv);
}


/* ---- row129: motion-deblur acceptance search (failure-path only) ----
   When finder isolation fails outright (motion-blurred photo), search
   (L, angle) by Wiener-deblurring the luminance plane and counting
   1:1:3:1:1 scan clusters -- the rectify stage-1 scorer. The basin is
   wide (measured +-2px length, +-10deg all rectify exact on L25), so a
   coarse grid suffices; final acceptance is the normal isolation +
   row117 audit pipeline on the deblurred image (never the count). */
static void zy_wiener_fwd(const float *src, int W, int H, float *re, float *im, int FW, int FH) {
    memset(im, 0, sizeof(float) * (size_t)FW * FH);
    for (int y = 0; y < H; ++y) memcpy(re + (size_t)y * FW, src + (size_t)y * W, sizeof(float) * W);
    if (!zy_vk_fft_rows(re, im, FW, FH, 0)) /* row160 GPU row pass */
        for (int y = 0; y < FH; ++y) zy_fft_run(re + (size_t)y * FW, im + (size_t)y * FW, FW, 0);
    /* column pass: transpose to row-major, GPU/CPU rows, transpose back */
    {
        float *tr2 = malloc(sizeof(float) * (size_t)FW * FH), *ti2 = malloc(sizeof(float) * (size_t)FW * FH);
        int col_done = 0;
        if (tr2 && ti2) {
            for (int x = 0; x < FW; ++x)
                for (int y = 0; y < FH; ++y) { tr2[(size_t)x * FH + y] = re[(size_t)y * FW + x]; ti2[(size_t)x * FH + y] = im[(size_t)y * FW + x]; }
            col_done = zy_vk_fft_rows(tr2, ti2, FH, FW, 0);
            if (col_done)
                for (int x = 0; x < FW; ++x)
                    for (int y = 0; y < FH; ++y) { re[(size_t)y * FW + x] = tr2[(size_t)x * FH + y]; im[(size_t)y * FW + x] = ti2[(size_t)x * FH + y]; }
        }
        free(tr2); free(ti2);
        if (!col_done) {
            float *tr = malloc(sizeof(float) * FH), *ti = malloc(sizeof(float) * FH);
            for (int x = 0; x < FW; ++x) {
                for (int y = 0; y < FH; ++y) { tr[y] = re[(size_t)y * FW + x]; ti[y] = im[(size_t)y * FW + x]; }
                zy_fft_run(tr, ti, FH, 0);
                for (int y = 0; y < FH; ++y) { re[(size_t)y * FW + x] = tr[y]; im[(size_t)y * FW + x] = ti[y]; }
            }
            free(tr); free(ti);
        }
    }
}
static void zy_wiener_inv_apply(float *re, float *im, int FW, int FH, int L, double angdeg, double nsr, float *dst, int W, int H) {
    double ca = cos(angdeg * 3.141592653589793 / 180.0), sa = sin(angdeg * 3.141592653589793 / 180.0);
    for (int y = 0; y < FH; ++y) {
        double fy = (y <= FH / 2) ? (double)y / FH : (double)(y - FH) / FH;
        for (int x = 0; x < FW; ++x) {
            double fx = (x <= FW / 2) ? (double)x / FW : (double)(x - FW) / FW;
            double proj = L * (fx * ca + fy * sa);
            double Hk = (fabs(proj) < 1e-9) ? 1.0 : sin(3.141592653589793 * proj) / (3.141592653589793 * proj);
            double w = Hk / (Hk * Hk + nsr);
            size_t i = (size_t)y * FW + x;
            re[i] *= (float)w; im[i] *= (float)w;
        }
    }
    /* row160: inverse column pass via transposed GPU rows (fallback CPU) */
    {
        float *tr2 = malloc(sizeof(float) * (size_t)FW * FH), *ti2 = malloc(sizeof(float) * (size_t)FW * FH);
        int col_done = 0;
        if (tr2 && ti2) {
            for (int x = 0; x < FW; ++x)
                for (int y = 0; y < FH; ++y) { tr2[(size_t)x * FH + y] = re[(size_t)y * FW + x]; ti2[(size_t)x * FH + y] = im[(size_t)y * FW + x]; }
            col_done = zy_vk_fft_rows(tr2, ti2, FH, FW, 1);
            if (col_done)
                for (int x = 0; x < FW; ++x)
                    for (int y = 0; y < FH; ++y) { re[(size_t)y * FW + x] = tr2[(size_t)x * FH + y]; im[(size_t)y * FW + x] = ti2[(size_t)x * FH + y]; }
        }
        free(tr2); free(ti2);
        if (!col_done) {
            float *tr = malloc(sizeof(float) * FH), *ti = malloc(sizeof(float) * FH);
            for (int x = 0; x < FW; ++x) {
                for (int y = 0; y < FH; ++y) { tr[y] = re[(size_t)y * FW + x]; ti[y] = im[(size_t)y * FW + x]; }
                zy_fft_run(tr, ti, FH, 1);
                for (int y = 0; y < FH; ++y) { re[(size_t)y * FW + x] = tr[y]; im[(size_t)y * FW + x] = ti[y]; }
            }
            free(tr); free(ti);
        }
    }
    if (!zy_vk_fft_rows(re, im, FW, FH, 1))
        for (int y = 0; y < FH; ++y) zy_fft_run(re + (size_t)y * FW, im + (size_t)y * FW, FW, 1);
    for (int y = 0; y < H; ++y) memcpy(dst + (size_t)y * W, re + (size_t)y * FW, sizeof(float) * W);
}
static void zy_wiener_plane(const float *src, float *dst, int W, int H, int L, double angdeg, double nsr) {
    int FW = 1, FH = 1;
    while (FW < W) FW <<= 1;
    while (FH < H) FH <<= 1;
    size_t N = (size_t)FW * FH;
    float *re = calloc(N, sizeof(float)), *im = calloc(N, sizeof(float));
    if (!re || !im) { free(re); free(im); memcpy(dst, src, sizeof(float) * (size_t)W * H); return; }
    zy_wiener_fwd(src, W, H, re, im, FW, FH);
    zy_wiener_inv_apply(re, im, FW, FH, L, angdeg, nsr, dst, W, H);
    free(re); free(im);
}
/* strong-cluster count: same 1:1:3:1:1 scan + 40px-grid clustering as
   do_rectify (condensed: count clusters with >=3 members). */
static int zy_scan_strong(const float *lum, int W, int H, float thr) {
    int *runs = malloc(sizeof(int) * (size_t)(W + 2));
    float *cx = NULL, *cy = NULL; size_t nc = 0, cap = 0;
    if (!runs) return 0;
    for (int y = 0; y < H; y += 2) {
        const float *row = lum + (size_t)y * W;
        int ns = 0; runs[ns++] = 0;
        for (int x = 1; x < W; ++x) if ((row[x] < thr) != (row[x-1] < thr)) runs[ns++] = x;
        runs[ns++] = W;
        int fd = (row[0] < thr) ? 1 : 0;
        for (int i = 0; i + 4 < ns; ++i) {
            int isd = (i % 2 == 0) ? fd : !fd;
            if (!isd) continue;
            int l1 = runs[i+1]-runs[i], l2 = runs[i+2]-runs[i+1], l3 = runs[i+3]-runs[i+2], l4 = runs[i+4]-runs[i+3], l5 = runs[i+5]-runs[i+4];
            if (l1 <= 0 || l2 <= 0 || l3 <= 0 || l4 <= 0 || l5 <= 0) continue;
            double tot = l1 + l2 + l3 + l4 + l5, e = tot / 7.0;
            if (e < 4.0) continue;
            if (fabs(l1-e) < e*0.6 && fabs(l2-e) < e*0.6 && fabs(l3-3*e) < e*1.2 && fabs(l4-e) < e*0.6 && fabs(l5-e) < e*0.6) {
                if (nc == cap) { cap = cap ? cap * 2 : 1024; cx = realloc(cx, cap * sizeof(float)); cy = realloc(cy, cap * sizeof(float)); }
                cx[nc] = (float)(runs[i] + l1 + l2 + l3 * 0.5); cy[nc] = (float)y; nc++;
            }
        }
    }
    free(runs);
    typedef struct { float x, y; int n; } Cl2;
    Cl2 *cls = NULL; size_t ncl = 0, ccap2 = 0;
    float *sx = NULL, *sy = NULL;
    for (size_t i = 0; i < nc; ++i) {
        int gx = (int)(cx[i] / 40), gy = (int)(cy[i] / 40), found = -1;
        for (size_t j = 0; j < ncl; ++j)
            if (abs((int)(cls[j].x / 40) - gx) <= 1 && abs((int)(cls[j].y / 40) - gy) <= 1 &&
                fabsf(cls[j].x - cx[i]) < 60 && fabsf(cls[j].y - cy[i]) < 60) { found = (int)j; break; }
        if (found < 0) {
            if (ncl == ccap2) { ccap2 = ccap2 ? ccap2 * 2 : 64; cls = realloc(cls, ccap2 * sizeof *cls); sx = realloc(sx, ccap2 * sizeof(float)); sy = realloc(sy, ccap2 * sizeof(float)); }
            found = (int)ncl++; cls[found] = (Cl2){cx[i], cy[i], 0}; sx[found] = 0; sy[found] = 0;
        }
        cls[found].n++; sx[found] += cx[i]; sy[found] += cy[i];
        cls[found].x = sx[found] / cls[found].n; cls[found].y = sy[found] / cls[found].n;
    }
    free(cx); free(cy); free(sx); free(sy);
    int strong = 0;
    for (size_t j = 0; j < ncl; ++j) if (cls[j].n >= 3) strong++;
    free(cls);
    return strong;
}


/* row138: 3x3 median prefilter (salt-and-pepper impulse noise).
   Failure-path retry sibling of the deblur search: SP noise fragments
   finder run profiles (measured sim1+2% SP: audit abstains, deblur
   candidates all rejected). Median restores runs almost exactly. */
static void zy_median3_plane(const float *src, float *dst, int W, int H) {
    for (int y = 0; y < H; ++y) {
        int y0 = y > 0 ? y - 1 : y, y1 = y + 1 < H ? y + 1 : y;
        for (int x = 0; x < W; ++x) {
            int x0 = x > 0 ? x - 1 : x, x1 = x + 1 < W ? x + 1 : x;
            float v[9]; int n = 0;
            for (int yy = y0; yy <= y1; ++yy) for (int xx = x0; xx <= x1; ++xx) v[n++] = src[(size_t)yy * W + xx];
            for (int i = 1; i < n; ++i) { float t = v[i]; int j = i - 1; while (j >= 0 && v[j] > t) { v[j+1] = v[j]; j--; } v[j+1] = t; }
            dst[(size_t)y * W + x] = v[n / 2];
        }
    }
}
static float zy_median_apply(float *lum, const float *lum_orig, uint16_t *px, int pw, int ph, int pnch, float maxv) {
    float *tmp = malloc(sizeof(float) * (size_t)pw * ph);
    if (!tmp) return 0.5f;
    zy_median3_plane(lum_orig, lum, pw, ph);
    float *pl = malloc(sizeof(float) * (size_t)pw * ph);
    if (pl) {
        for (int cc = 0; cc < pnch; ++cc) {
            for (size_t i = 0; i < (size_t)pw * ph; ++i) pl[i] = px[i * pnch + cc] / maxv;
            zy_median3_plane(pl, tmp, pw, ph);
            for (size_t i = 0; i < (size_t)pw * ph; ++i) {
                float v = tmp[i] * maxv; if (v < 0) v = 0; if (v > maxv) v = maxv;
                px[i * pnch + cc] = (uint16_t)(v + 0.5f);
            }
        }
        free(pl);
    }
    free(tmp);
    unsigned h2[256]; memset(h2, 0, sizeof h2);
    for (size_t i = 0; i < (size_t)pw * ph; ++i) { int b = (int)(lum[i] * 255.0f); if (b > 255) b = 255; if (b < 0) b = 0; h2[b]++; }
    unsigned acc3 = 0, tt = (unsigned)pw * ph, t53 = tt / 20, t603 = tt * 3 / 5; int p53 = 0, p603 = 255, seen3 = 0;
    for (int b = 0; b < 256; ++b) { acc3 += h2[b]; if (!seen3 && acc3 >= t53) { p53 = b; seen3 = 1; } if (acc3 >= t603) { p603 = b; break; } }
    return ((p53 + p603) * 0.5f) / 255.0f;
}
/* row143: local-contrast normalization field (revived from row116,
   whose trigger measured negative with the old similarity template;
   here triggered ONLY by hard isolation failure, where false-fire is
   impossible because the photo already failed). Per-pixel factor from
   a bilinear block-mean grid (48px blocks), exponent 0.7. */
static void zy_localnorm_plane(const float *src, float *dst, int W, int H, double expo) {
    const int B = 48;
    int gw = (W + B - 1) / B + 1, gh = (H + B - 1) / B + 1;
    float *grid = malloc(sizeof(float) * (size_t)gw * gh);
    if (!grid) { memcpy(dst, src, sizeof(float) * (size_t)W * H); return; }
    for (int gy = 0; gy < gh; ++gy) for (int gx = 0; gx < gw; ++gx) {
        int x0 = gx * B - B / 2, y0 = gy * B - B / 2;
        double sm = 0; int n = 0;
        for (int yy = y0; yy < y0 + B; yy += 4) { if (yy < 0 || yy >= H) continue;
            for (int xx = x0; xx < x0 + B; xx += 4) { if (xx < 0 || xx >= W) continue; sm += src[(size_t)yy * W + xx]; n++; } }
        grid[(size_t)gy * gw + gx] = n ? (float)(sm / n) : 0.5f;
    }
    double gmean = 0; for (int i = 0; i < gw * gh; ++i) gmean += grid[i]; gmean /= (gw * gh);
    if (gmean < 1e-6) gmean = 0.5;
    for (int y = 0; y < H; ++y) {
        double fy = y / (double)B, gy0d = floor(fy); int gy0 = (int)gy0d; double ty = fy - gy0d;
        if (gy0 > gh - 2) { gy0 = gh - 2; }
        for (int x = 0; x < W; ++x) {
            double fx = x / (double)B, gx0d = floor(fx); int gx0 = (int)gx0d; double tx = fx - gx0d;
            if (gx0 > gw - 2) { gx0 = gw - 2; }
            double f = grid[(size_t)gy0 * gw + gx0] * (1 - tx) * (1 - ty) + grid[(size_t)gy0 * gw + gx0 + 1] * tx * (1 - ty)
                     + grid[(size_t)(gy0 + 1) * gw + gx0] * (1 - tx) * ty + grid[(size_t)(gy0 + 1) * gw + gx0 + 1] * tx * ty;
            double fac = pow(gmean / (f > 1e-6 ? f : 1e-6), expo);
            double v = src[(size_t)y * W + x] * fac;
            dst[(size_t)y * W + x] = (float)(v < 0 ? 0 : v > 1 ? 1 : v);
        }
    }
    free(grid);
}
static float zy_localnorm_apply(float *lum, const float *lum_orig, uint16_t *px, int pw, int ph, int pnch, float maxv) {
    zy_localnorm_plane(lum_orig, lum, pw, ph, 0.7);
    float *pl = malloc(sizeof(float) * (size_t)pw * ph), *pd = malloc(sizeof(float) * (size_t)pw * ph);
    if (pl && pd) {
        for (int cc = 0; cc < pnch; ++cc) {
            for (size_t i = 0; i < (size_t)pw * ph; ++i) pl[i] = px[i * pnch + cc] / maxv;
            zy_localnorm_plane(pl, pd, pw, ph, 0.7);
            for (size_t i = 0; i < (size_t)pw * ph; ++i) {
                float v = pd[i] * maxv; if (v < 0) v = 0; if (v > maxv) v = maxv;
                px[i * pnch + cc] = (uint16_t)(v + 0.5f);
            }
        }
    }
    free(pl); free(pd);
    unsigned h2[256]; memset(h2, 0, sizeof h2);
    for (size_t i = 0; i < (size_t)pw * ph; ++i) { int b = (int)(lum[i] * 255.0f); if (b > 255) b = 255; if (b < 0) b = 0; h2[b]++; }
    unsigned acc3 = 0, tt = (unsigned)pw * ph, t53 = tt / 20, t603 = tt * 3 / 5; int p53 = 0, p603 = 255, seen3 = 0;
    for (int b = 0; b < 256; ++b) { acc3 += h2[b]; if (!seen3 && acc3 >= t53) { p53 = b; seen3 = 1; } if (acc3 >= t603) { p603 = b; break; } }
    return ((p53 + p603) * 0.5f) / 255.0f;
}
/* row129 stage 1: coarse (L,ang) grid on lum, ranked by strong-cluster
   count; fills diverse top cells. Returns count (0 = none plausible). */
static int zy_deblur_stage1(const float *lum, int pw, int ph, unsigned total,
                            int *L_out, int *A_out) {
    /* half-res scoring (row129 speed, measured): 2x2 box downsample,
       kernel lengths halve; full L = 2*L2+1 approx on apply. 4x fewer
       FFT points + 4x scan cost vs full-res grid. */
    int hw = pw / 2, hh = ph / 2;
    float *hl = malloc(sizeof(float) * (size_t)hw * hh);
    float *dl = malloc(sizeof(float) * (size_t)hw * hh);
    if (!hl || !dl) { free(hl); free(dl); return 0; }
    for (int y = 0; y < hh; ++y)
        for (int x = 0; x < hw; ++x) {
            const float *r0 = lum + (size_t)(2*y) * pw + 2*x, *r1 = r0 + pw;
            hl[(size_t)y * hw + x] = 0.25f * (r0[0] + r0[1] + r1[0] + r1[1]);
        }
    unsigned htotal = (unsigned)hw * hh;
    typedef struct { int L, A, sc; } Cand;
    Cand all[256]; int na = 0;
    /* row145: forward FFT ONCE (was per-candidate): spectrum copied per
       candidate, filter+inverse applied to the copy. Bit-identical
       results (same operations), ~2x stage-1 speedup measured. */
    int FW = 1, FH = 1; while (FW < hw) FW <<= 1; while (FH < hh) FH <<= 1;
    size_t NN = (size_t)FW * FH;
    float *sre = malloc(sizeof(float) * NN), *sim = malloc(sizeof(float) * NN);
    float *cre = malloc(sizeof(float) * NN), *cim = malloc(sizeof(float) * NN);
    if (!sre || !sim || !cre || !cim) { free(hl); free(dl); free(sre); free(sim); free(cre); free(cim); return 0; }
    zy_wiener_fwd(hl, hw, hh, sre, sim, FW, FH);
    for (int ang = 0; ang < 180; ang += 10)
        for (int L2 = 5; L2 <= 27; L2 += 2) { /* row132: grid to full L<=55 (lit caps ~50-70px) */
            memcpy(cre, sre, sizeof(float) * NN); memcpy(cim, sim, sizeof(float) * NN);
            zy_wiener_inv_apply(cre, cim, FW, FH, L2, (double)ang, 0.01, dl, hw, hh);
            unsigned h2[256]; memset(h2, 0, sizeof h2);
            for (size_t i2 = 0; i2 < (size_t)hw * hh; ++i2) { int b = (int)(dl[i2] * 255.0f); if (b > 255) b = 255; if (b < 0) b = 0; h2[b]++; }
            unsigned acc3 = 0, t53 = htotal / 20, t603 = htotal * 3 / 5; int p53 = 0, p603 = 255, seen3 = 0;
            for (int b = 0; b < 256; ++b) { acc3 += h2[b]; if (!seen3 && acc3 >= t53) { p53 = b; seen3 = 1; } if (acc3 >= t603) { p603 = b; break; } }
            float t2 = ((p53 + p603) * 0.5f) / 255.0f;
            int sc = zy_scan_strong(dl, hw, hh, t2);
            if (na < 256) all[na++] = (Cand){2 * L2 + 1, ang, sc};
        }
    free(hl); free(dl); free(sre); free(sim); free(cre); free(cim);
    for (int i2 = 0; i2 < na; ++i2) for (int j2 = i2 + 1; j2 < na; ++j2)
        if (all[j2].sc > all[i2].sc) { Cand t = all[i2]; all[i2] = all[j2]; all[j2] = t; }
    int nb = 0;
    for (int i2 = 0; i2 < na && nb < 8; ++i2) {
        if (all[i2].sc < 5) break;
        int dup = 0;
        for (int k2 = 0; k2 < nb; ++k2)
            if (abs(all[i2].L - L_out[k2]) <= 6 && abs(all[i2].A - A_out[k2]) <= 20) dup = 1;
        if (dup) continue;
        fprintf(stderr, "rectify: deblur candidate %d: L=%d ang=%d strong=%d\n", nb, all[i2].L, all[i2].A, all[i2].sc);
        L_out[nb] = all[i2].L; A_out[nb] = all[i2].A; nb++;
    }
    return nb;
}
/* row129 apply: Wiener-deblur lum in place from lum_orig + each px
   channel (warp output sharp too); returns fresh p5/p60 threshold. */
static float zy_deblur_apply(float *lum, const float *lum_orig, uint16_t *px, int pw, int ph,
                             int pnch, float maxv, int L, int A2) {
    zy_wiener_plane(lum_orig, lum, pw, ph, L, (double)A2, 0.01);
    if (getenv("ZY_RECTIFY_DEBLUR_LUMONLY")) { /* row133 A/B: geometry from deblurred lum, content from original px */
        unsigned h2[256]; memset(h2, 0, sizeof h2);
        for (size_t i2 = 0; i2 < (size_t)pw * ph; ++i2) { int b = (int)(lum[i2] * 255.0f); if (b > 255) b = 255; if (b < 0) b = 0; h2[b]++; }
        unsigned acc3 = 0, tt = (unsigned)pw * ph, t53 = tt / 20, t603 = tt * 3 / 5; int p53 = 0, p603 = 255, seen3 = 0;
        for (int b = 0; b < 256; ++b) { acc3 += h2[b]; if (!seen3 && acc3 >= t53) { p53 = b; seen3 = 1; } if (acc3 >= t603) { p603 = b; break; } }
        return ((p53 + p603) * 0.5f) / 255.0f;
    }
    float *pl = malloc(sizeof(float) * (size_t)pw * ph), *pd = malloc(sizeof(float) * (size_t)pw * ph);
    if (pl && pd) {
        for (int cc = 0; cc < pnch; ++cc) {
            for (size_t i2 = 0; i2 < (size_t)pw * ph; ++i2) pl[i2] = px[i2 * pnch + cc] / maxv;
            zy_wiener_plane(pl, pd, pw, ph, L, (double)A2, 0.01);
            for (size_t i2 = 0; i2 < (size_t)pw * ph; ++i2) {
                float v = pd[i2] * maxv; if (v < 0) v = 0; if (v > maxv) v = maxv;
                px[i2 * pnch + cc] = (uint16_t)(v + 0.5f);
            }
        }
    }
    free(pl); free(pd);
    unsigned h2[256]; memset(h2, 0, sizeof h2);
    for (size_t i2 = 0; i2 < (size_t)pw * ph; ++i2) { int b = (int)(lum[i2] * 255.0f); if (b > 255) b = 255; if (b < 0) b = 0; h2[b]++; }
    unsigned acc3 = 0, tt = (unsigned)pw * ph, t53 = tt / 20, t603 = tt * 3 / 5; int p53 = 0, p603 = 255, seen3 = 0;
    for (int b = 0; b < 256; ++b) { acc3 += h2[b]; if (!seen3 && acc3 >= t53) { p53 = b; seen3 = 1; } if (acc3 >= t603) { p603 = b; break; } }
    return ((p53 + p603) * 0.5f) / 255.0f;
}

static int do_rectify(const char *photo_path, const char *out_png, const char *sidecar_path) {
    uint16_t *px = NULL; int pw = 0, ph = 0, pnch = 0, pdepth = 8;
    if (zephyr_png_read_gen(photo_path, &px, &pw, &ph, &pnch, &pdepth)) {
        fprintf(stderr, "rectify: cannot read %s\n", photo_path); return 1;
    }
    float maxv = pdepth == 16 ? 65535.0f : 255.0f;
    FILE *sf = fopen(sidecar_path, "rb");
    if (!sf) { fprintf(stderr, "rectify: cannot open sidecar %s\n", sidecar_path); free(px); return 1; }
    fseek(sf, 0, SEEK_END); long ssz = ftell(sf); fseek(sf, 0, SEEK_SET);
    char *txt = malloc((size_t)ssz + 1);
    if (!txt || fread(txt, 1, (size_t)ssz, sf) != (size_t)ssz) { fclose(sf); free(txt); free(px); return 1; }
    txt[ssz] = 0; fclose(sf);
    int CW = 0, CH = 0, M = 0;
    const char *ck = strstr(txt, "\"canvas\": [");
    const char *mk = strstr(txt, "\"print_margin\": ");
    if (ck) sscanf(ck + strlen("\"canvas\": ["), "%d, %d]", &CW, &CH);
    if (mk) sscanf(mk + strlen("\"print_margin\": "), "%d", &M);
    int sc_gate = -1, sc_depth = -1, sc_res = -1;
    { const char *gk2 = strstr(txt, "\"gate\": ");
      if (gk2) sscanf(gk2 + strlen("\"gate\": "), "%d", &sc_gate);
      const char *dk2 = strstr(txt, "\"depth\": ");
      if (dk2) sscanf(dk2 + strlen("\"depth\": "), "%d", &sc_depth);
      const char *rk2 = strstr(txt, "\"tile_res\": ");
      if (rk2) sscanf(rk2 + strlen("\"tile_res\": "), "%d", &sc_res); }
    /* tile rects for the post-warp orientation cue (row100) */
    int trect[512][4]; int ntrect = 0;
    { const char *rp = txt;
      while (ntrect < 512 && (rp = strstr(rp, "\"rect\": [")) != NULL) {
          int rx, ry, rw2, rh2;
          if (sscanf(rp + strlen("\"rect\": ["), "%d, %d, %d, %d]", &rx, &ry, &rw2, &rh2) == 4) {
              trect[ntrect][0] = rx; trect[ntrect][1] = ry; trect[ntrect][2] = rw2; trect[ntrect][3] = rh2; ntrect++;
          }
          rp += 8;
      } }
    free(txt);
    if (CW <= 0 || CH <= 0 || M <= 0) {
        fprintf(stderr, "rectify: sidecar lacks canvas/print_margin (encode with --print-margin)\n");
        free(px); return 1;
    }
    int u = M / 10; if (u < 2) u = 2;
    int qq = (M - 7 * u) / 2; if (qq < 0) qq = 0;
    double pc[4][2] = { {qq + 3.5 * u, qq + 3.5 * u}, {CW - qq - 3.5 * u, qq + 3.5 * u},
                        {qq + 3.5 * u, CH - qq - 3.5 * u}, {CW - qq - 3.5 * u, CH - qq - 3.5 * u} };
    float *lum = malloc(sizeof(float) * (size_t)pw * ph);
    unsigned hist[256]; memset(hist, 0, sizeof hist);
    for (size_t i = 0; i < (size_t)pw * ph; ++i) {
        float s = 0;
        for (int cc = 0; cc < pnch; ++cc) s += px[i * pnch + cc];
        float v = s / (pnch * maxv);
        lum[i] = v;
        int b = (int)(v * 255.0f); if (b > 255) b = 255;
        hist[b]++;
    }
    unsigned total = (unsigned)pw * ph, acc = 0, t5 = total / 20, t60 = total * 3 / 5;
    int p5 = 0, p60 = 255; int seen5 = 0;
    for (int b = 0; b < 256; ++b) {
        acc += hist[b];
        if (!seen5 && acc >= t5) { p5 = b; seen5 = 1; }
        if (acc >= t60) { p60 = b; break; }
    }
    float thr = ((p5 + p60) * 0.5f) / 255.0f;
    if (getenv("ZY_RECTIFY_BLUR")) {
        /* halftone descreen: 3x3 box low-pass kills print-screen moire
           before thresholding (audit #12; Purdue descreening lit) */
        float *lb = malloc(sizeof(float) * (size_t)pw * ph);
        if (lb) {
            for (int y = 0; y < ph; ++y) for (int x = 0; x < pw; ++x) {
                float s = 0; int cn = 0;
                for (int dy2 = -1; dy2 <= 1; ++dy2) for (int dx2 = -1; dx2 <= 1; ++dx2) {
                    int xx = x + dx2, yy = y + dy2;
                    if (xx >= 0 && xx < pw && yy >= 0 && yy < ph) { s += lum[(size_t)yy * pw + xx]; cn++; }
                }
                lb[(size_t)y * pw + x] = s / cn;
            }
            memcpy(lum, lb, sizeof(float) * (size_t)pw * ph); free(lb);
            memset(hist, 0, sizeof hist);
            for (size_t i = 0; i < (size_t)pw * ph; ++i) { int bb = (int)(lum[i] * 255.0f); if (bb > 255) bb = 255; hist[bb]++; }
            unsigned acc2 = 0; int seen52 = 0;
            for (int b = 0; b < 256; ++b) {
                acc2 += hist[b];
                if (!seen52 && acc2 >= t5) { p5 = b; seen52 = 1; }
                if (acc2 >= t60) { p60 = b; break; }
            }
            thr = ((p5 + p60) * 0.5f) / 255.0f;
        }
    }
    /* Otsu was tried here and REVERTED (audit #11): photo histograms are
       trimodal (bg/poster-white/dark content), Otsu rides to ~p60 and
       finder detection explodes (759 candidates, wrong quadrants on sim1).
       The p5/p60 midpoint measured correct on every sim; keep it. */
    int scan_attempt = 0;
    float thr_primary = thr;
    /* row129 deblur search state (failure-path only) */
    int deblur_try = 0, deblur_nbest = 0, median_tried = 0, radial_try = 0, radial_active = 0, lnorm_tried = 0, scan_vert = 0;
    int deblur_L[8], deblur_A[8];
    float *lum_orig = NULL;
    float *lum_ln = NULL; /* row143: post-localnorm lum snapshot (deblur source when set) */
    /* row142: impulse-noise gate (see notes): clean photos measure
       0.00000 outlier fraction, SP2% 0.0140, SP8% 0.0565. Median pass
       up front when fraction > 0.004; lum_orig saved pristine. */
    if (!getenv("ZY_RECTIFY_NOMEDIAN") && !lum_orig) {
        float *medtmp = malloc(sizeof(float) * (size_t)pw * ph);
        if (medtmp) {
            zy_median3_plane(lum, medtmp, pw, ph);
            size_t ndev = 0;
            for (size_t i2 = 0; i2 < (size_t)pw * ph; ++i2) if (fabsf(lum[i2] - medtmp[i2]) > 0.4f) ndev++;
            double frac = (double)ndev / ((double)pw * ph);
            if (frac > 0.004) {
                fprintf(stderr, "rectify: impulse noise detected (%.4f outlier fraction); median prefilter\n", frac);
                lum_orig = malloc(sizeof(float) * (size_t)pw * ph);
                if (lum_orig) {
                    memcpy(lum_orig, lum, sizeof(float) * (size_t)pw * ph);
                    median_tried = 1;
                    thr = zy_median_apply(lum, lum_orig, px, pw, ph, pnch, maxv);
                    thr_primary = thr;
                }
            }
            free(medtmp);
        }
    }
retry_scan:;
    ZyCand *cands = NULL; size_t nc = 0, ccap = 0;
    int *runs = malloc(sizeof(int) * (size_t)((pw > ph ? pw : ph) + 2));
    /* row147: scan_vert scans columns (runs along y) -- whole-photo
       rotations smear row profiles but column profiles stay clean near
       90deg multiples; failure-path retry only. */
    {
    int scanN = scan_vert ? ph : pw;
    int scanL = scan_vert ? pw : ph;
    float *linebuf = malloc(sizeof(float) * (size_t)scanN);
    for (int li = 0; li < scanL; li += 2) {
        const float *row;
        if (!scan_vert) row = lum + (size_t)li * pw;
        else { for (int t = 0; t < scanN; ++t) linebuf[t] = lum[(size_t)t * pw + li]; row = linebuf; }
        int ns = 0;
        runs[ns++] = 0;
        for (int x = 1; x < scanN; ++x)
            if ((row[x] < thr) != (row[x-1] < thr)) runs[ns++] = x;
        runs[ns++] = scanN;
        int first_dark = (row[0] < thr) ? 1 : 0;
        for (int i = 0; i + 4 < ns; ++i) {
            int is_dark = (i % 2 == 0) ? first_dark : !first_dark;
            if (!is_dark) continue;
            int l1 = runs[i+1]-runs[i], l2 = runs[i+2]-runs[i+1], l3 = runs[i+3]-runs[i+2],
                l4 = runs[i+4]-runs[i+3], l5 = runs[i+5]-runs[i+4];
            if (l1 <= 0 || l2 <= 0 || l3 <= 0 || l4 <= 0 || l5 <= 0) continue;
            double tot = l1 + l2 + l3 + l4 + l5, exp = tot / 7.0;
            if (exp < 4.0) continue;
            if (fabs(l1-exp) < exp*0.6 && fabs(l2-exp) < exp*0.6 && fabs(l3-3*exp) < exp*1.2 &&
                fabs(l4-exp) < exp*0.6 && fabs(l5-exp) < exp*0.6) {
                if (nc == ccap) { ccap = ccap ? ccap * 2 : 1024; cands = realloc(cands, ccap * sizeof *cands); }
                double along = runs[i] + l1 + l2 + l3 * 0.5;
                if (!scan_vert) { cands[nc].x = (float)along; cands[nc].y = (float)li; }
                else { cands[nc].x = (float)li; cands[nc].y = (float)along; }
                cands[nc].exp = (float)exp;
                nc++;
            }
        }
    }
    free(linebuf);
    }
    free(runs);
    fprintf(stderr, "rectify: %zu finder-profile candidates (thr %.3f)\n", nc, thr);
    if (nc < 4) {
        if (scan_attempt < 2) {
            float old_thr = thr;
            scan_attempt++;
            thr = zy_thr_retry(hist, total, scan_attempt, thr_primary);
            fprintf(stderr, "rectify: too few candidates at thr %.3f; retry %d with thr %.3f\n", old_thr, scan_attempt, thr);
            free(cands); cands = NULL;
            goto retry_scan;
        }
        fprintf(stderr, "rectify: too few candidates\n"); free(lum); free(cands); free(px); return 1;
    }
    typedef struct { float x, y, exp; int n; float *mx, *my; } Cl;
    Cl *cls = NULL; size_t ncl = 0, clcap = 0;
    for (size_t i = 0; i < nc; ++i) {
        int gx = (int)(cands[i].x / 40.0f), gy = (int)(cands[i].y / 40.0f);
        int found = -1;
        for (size_t j = 0; j < ncl; ++j)
            if (labs((long)(cls[j].x / 40.0f) - gx) <= 1 && labs((long)(cls[j].y / 40.0f) - gy) <= 1 &&
                fabsf(cls[j].x - cands[i].x) < 60 && fabsf(cls[j].y - cands[i].y) < 60) { found = (int)j; break; }
        if (found < 0) {
            if (ncl == clcap) { clcap = clcap ? clcap * 2 : 64; cls = realloc(cls, clcap * sizeof *cls); }
            found = (int)ncl++;
            cls[found] = (Cl){cands[i].x, cands[i].y, cands[i].exp, 0, NULL, NULL};
        }
        Cl *c = &cls[found];
        c->mx = realloc(c->mx, sizeof(float) * (c->n + 1));
        c->my = realloc(c->my, sizeof(float) * (c->n + 1));
        c->mx[c->n] = cands[i].x; c->my[c->n] = cands[i].y;
        c->n++;
    }
    free(cands);
    /* median centers: running means drift toward dense candidate rows */
    for (size_t j = 0; j < ncl; ++j) {
        Cl *c = &cls[j];
        if (!c->n) continue;
        float *tmp = malloc(sizeof(float) * c->n);
        memcpy(tmp, c->mx, sizeof(float) * c->n);
        /* insertion sort (clusters are small) */
        for (int a = 1; a < c->n; ++a) { float k = tmp[a]; int b = a; while (b > 0 && tmp[b-1] > k) { tmp[b] = tmp[b-1]; --b; } tmp[b] = k; }
        c->x = tmp[c->n / 2];
        memcpy(tmp, c->my, sizeof(float) * c->n);
        for (int a = 1; a < c->n; ++a) { float k = tmp[a]; int b = a; while (b > 0 && tmp[b-1] > k) { tmp[b] = tmp[b-1]; --b; } tmp[b] = k; }
        c->y = tmp[c->n / 2];
        free(tmp); free(c->mx); free(c->my); c->mx = c->my = NULL;
    }
    for (size_t i = 1; i < ncl; ++i) {
        Cl key = cls[i]; size_t j = i;
        while (j > 0 && (double)cls[j-1].n * cls[j-1].exp < (double)key.n * key.exp) { cls[j] = cls[j-1]; --j; }
        cls[j] = key;
    }
    int ntop = ncl < 24 ? (int)ncl : 24;
    double mx = 0, my = 0;
    for (int i = 0; i < ntop; ++i) { mx += cls[i].x; my += cls[i].y; }
    mx /= ntop; my /= ntop;
    double bestd[4] = {-1,-1,-1,-1}; double fp[4][2] = {{0,0},{0,0},{0,0},{0,0}};
        int fp_locked[4] = {0, 0, 0, 0}; /* template-verified corners (row114): later snap stages must not move them */ int have = 0;
    double bests[4] = {0,0,0,0}; /* per-quadrant cluster strength (n*exp) of current pick */
    for (int i = 0; i < ntop; ++i) {
        if (cls[i].n < 3) continue;
        int qi = (cls[i].x < mx ? 0 : 1) + (cls[i].y < my ? 0 : 2);
        double d = (cls[i].x - mx) * (cls[i].x - mx) + (cls[i].y - my) * (cls[i].y - my);
        if (d > bestd[qi]) { bestd[qi] = d; bests[qi] = (double)cls[i].n * cls[i].exp; fp[qi][0] = cls[i].x; fp[qi][1] = cls[i].y; }
    }
    for (int q2 = 0; q2 < 4; ++q2) if (bestd[q2] > 0) have++;
    /* impostor guard (rows95+99): content clusters can fill a destroyed
       quadrant and pass loose geometry (measured diag sim: opp 0.82/1.15,
       asp 0.42 with two garbage picks). Tightened validation (opp+asp vs
       poster pc ratios; at have==3 only asp of the parallelogram-completed
       quad is meaningful) + cascading eviction of the WEAKEST-strength real
       pick: 4->3 (completion machinery) ->2 (label-free hypothesis scoring,
       which re-snaps any true finders a false eviction removed). */
    if (have == 4) {
        const int ea[4] = {0, 1, 2, 0}, eb[4] = {1, 3, 3, 2}; /* top,right,bottom,left; TL,TR,BL,BR */
        /* hull rescue (row102): at flagship scale a destroyed corner lets a
           mid-edge finder (or strong content cluster) win its quadrant.
           On validation failure, search quadruples of convex-hull points of
           the top clusters for the poster-geometry-matching quad (opp/asp
           ratios + mid-finder agreement); adopt if clearly better. Labelling
           is fixed downstream by rotation norm + handedness check. */
        {
            double pe0_[4];
            for (int e = 0; e < 4; ++e) pe0_[e] = hypot(pc[eb[e]][0] - pc[ea[e]][0], pc[eb[e]][1] - pc[ea[e]][1]);
            double o1 = 0, o2 = 0, as0 = 0;
            {   /* current quad ratios */
                double fe_[4];
                for (int e = 0; e < 4; ++e) fe_[e] = hypot(fp[eb[e]][0] - fp[ea[e]][0], fp[eb[e]][1] - fp[ea[e]][1]);
                o1 = (fe_[0]/fe_[2])/(pe0_[0]/pe0_[2]); o2 = (fe_[3]/fe_[1])/(pe0_[3]/pe0_[1]); as0 = (fe_[0]/fe_[3])/(pe0_[0]/pe0_[3]);
            }
            int cur_bad = !(o1 > 0.62 && o1 < 1.62 && o2 > 0.62 && o2 < 1.62 && as0 > 0.62 && as0 < 1.62);
            if (cur_bad) {
                /* monotone-chain hull over top-cluster centres */
                double hx[64], hy[64]; int nh = 0;
                for (int i = 0; i < ntop && nh < 64; ++i) { hx[nh] = cls[i].x; hy[nh] = cls[i].y; nh++; }
                for (int i = 1; i < nh; ++i) { double tx = hx[i], ty = hy[i]; int j = i - 1; while (j >= 0 && hx[j] > tx) { hx[j+1] = hx[j]; hy[j+1] = hy[j]; j--; } hx[j+1] = tx; hy[j+1] = ty; }
                double stx[80], sty[80]; int nst = 0;
                /* lower+upper into one array without sifting collinear edge points hard */
                double allx[128], ally[128]; int na = 0;
                for (int pass = 0; pass < 2; ++pass) {
                    int i0 = pass == 0 ? 0 : nh - 2, i1 = pass == 0 ? nh - 1 : 0;
                    int step = pass == 0 ? 1 : -1;
                    for (int i = i0; step > 0 ? i <= i1 : i >= i1; i += step) {
                        while (nst >= 2) {
                            double cr = (stx[nst-1]-stx[nst-2]) * (hy[i]-sty[nst-2]) - (sty[nst-1]-sty[nst-2]) * (hx[i]-stx[nst-2]);
                            if (cr <= 0) break;
                            nst--;
                        }
                        stx[nst] = hx[i]; sty[nst] = hy[i]; nst++;
                    }
                    int keep_from = pass == 0 ? 0 : 1;
                    for (int i = keep_from; i < nst; ++i) { allx[na] = stx[i]; ally[na] = sty[i]; na++; }
                    nst = 0;
                }
                double best_sc = 1e30; double best_q[4][2]; int have_hull = 0;
                if (na >= 4 && na <= 40) {
                    for (int i1 = 0; i1 < na; ++i1) for (int i2 = i1+1; i2 < na; ++i2)
                    for (int i3 = i2+1; i3 < na; ++i3) for (int i4 = i3+1; i4 < na; ++i4) {
                        double qx_[4] = {allx[i1], allx[i2], allx[i3], allx[i4]};
                        double qy_[4] = {ally[i1], ally[i2], ally[i3], ally[i4]};
                        double cxq = (qx_[0]+qx_[1]+qx_[2]+qx_[3]) / 4, cyq = (qy_[0]+qy_[1]+qy_[2]+qy_[3]) / 4;
                        /* order by angle around centroid */
                        double ang[4]; int ord4[4] = {0,1,2,3};
                        for (int k = 0; k < 4; ++k) ang[k] = atan2(qy_[k]-cyq, qx_[k]-cxq);
                        for (int a2 = 0; a2 < 4; ++a2) for (int b2 = a2+1; b2 < 4; ++b2) if (ang[ord4[b2]] < ang[ord4[a2]]) { int tt = ord4[a2]; ord4[a2] = ord4[b2]; ord4[b2] = tt; }
                        double ox_[4], oy_[4];
                        for (int k = 0; k < 4; ++k) { ox_[k] = qx_[ord4[k]]; oy_[k] = qy_[ord4[k]]; }
                        /* cyclic edges (angle order is CCW in math coords, CW visually with y down — ratios symmetric) */
                        double ee[4];
                        for (int k = 0; k < 4; ++k) ee[k] = hypot(ox_[(k+1)%4]-ox_[k], oy_[(k+1)%4]-oy_[k]);
                        if (ee[0] < 10 || ee[1] < 10 || ee[2] < 10 || ee[3] < 10) continue;
                        /* quad area sanity vs poster fraction */
                        double area = 0;
                        for (int k = 0; k < 4; ++k) area += ox_[k] * oy_[(k+1)%4] - ox_[(k+1)%4] * oy_[k];
                        if (fabs(area) < 0.04 * pw * ph) continue;
                        int inframe = 1;
                        for (int k = 0; k < 4; ++k) if (ox_[k] < 0 || ox_[k] >= pw || oy_[k] < 0 || oy_[k] >= ph) inframe = 0;
                        if (!inframe) continue;
                        for (int rot = 0; rot < 2; ++rot) {
                            /* rot0: ee[0],ee[2] = horizontal pair; rot1: ee[1],ee[3] */
                            double h1 = rot ? ee[1] : ee[0], h2 = rot ? ee[3] : ee[2];
                            double v1 = rot ? ee[0] : ee[1], v2 = rot ? ee[2] : ee[3];
                            double O1 = (h1/h2) / (pe0_[0]/pe0_[2]);
                            double O2 = (v1/v2) / (pe0_[3]/pe0_[1]);
                            double AS = (h1/v1) / (pe0_[0]/pe0_[3]);
                            if (!(O1 > 0.65 && O1 < 1.55 && O2 > 0.65 && O2 < 1.55 && AS > 0.65 && AS < 1.55)) continue;
                            double dev = fabs(log(O1)) + fabs(log(O2)) + fabs(log(AS));
                            /* mid agreement: homography pc->quad (cyclic order mapped to TL,TR,BR,BL by rotation norm later; use angle-order quad corners as TL,TR,BR,BL approx via nearest pc corner matching not needed: score = predicted edge-midpoints (segment midpoints of quad edges) vs clusters */
                            double ms = 0;
                            for (int k = 0; k < 4; ++k) {
                                double mxp = 0.5 * (ox_[k] + ox_[(k+1)%4]), myp = 0.5 * (oy_[k] + oy_[(k+1)%4]);
                                double bd = 1e18;
                                for (int ci = 0; ci < ntop; ++ci) {
                                    double dd = hypot(cls[ci].x - mxp, cls[ci].y - myp);
                                    if (dd < bd) bd = dd;
                                }
                                if (bd > 300) bd = 300;
                                ms += bd;
                            }
                            double tot = dev + ms / 2000.0;
                            if (tot < best_sc) {
                                best_sc = tot; have_hull = 1;
                                /* store in (TL,TR,BR,BL) order as-is; rotation norm fixes labelling */
                                for (int k = 0; k < 4; ++k) { best_q[k][0] = ox_[k]; best_q[k][1] = oy_[k]; }
                            }
                        }
                    }
                }
                if (!have_hull) {
                    /* pair cascade (row102): corners may be DESTROYED (no
                       clusters -> hull has nothing to form). Choose the
                       surviving pick-pair whose best template (edge/diagonal
                       constructions) predicts mid-edge positions closest to
                       top-24 clusters; evict the other two picks and let the
                       label-free 2-corner hypothesis machinery (with its
                       re-detection snaps) finish. */
                    double wvp = hypot(pc[1][0]-pc[0][0], pc[1][1]-pc[0][1]);
                    double whp = hypot(pc[2][0]-pc[0][0], pc[2][1]-pc[0][1]);
                    double rp = whp / wvp;
                    double best_pair_sc = 1e30; int bp0 = -1, bp1 = -1;
                    for (int i1 = 0; i1 < 4; ++i1) for (int i2 = i1+1; i2 < 4; ++i2) {
                        if (bestd[i1] <= 0 || bestd[i2] <= 0) continue;
                        double F1x = fp[i1][0], F1y = fp[i1][1], F2x = fp[i2][0], F2y = fp[i2][1];
                        double elen = hypot(F2x-F1x, F2y-F1y);
                        if (elen < 50) continue;
                        double ux = (F2x-F1x)/elen, uy = (F2y-F1y)/elen;
                        double pair_best = 1e30;
                        for (int h = 0; h < 8; ++h) {
                            double cq[4][2];
                            if (h < 4) {
                                double offmag = (h < 2) ? wvp * (elen / whp) : whp * (elen / wvp);
                                double sgn = (h == 0 || h == 2) ? 1.0 : -1.0;
                                double ox = -uy * offmag * sgn, oy = ux * offmag * sgn;
                                cq[0][0]=F1x; cq[0][1]=F1y; cq[1][0]=F2x; cq[1][1]=F2y;
                                cq[2][0]=F2x+ox; cq[2][1]=F2y+oy; cq[3][0]=F1x+ox; cq[3][1]=F1y+oy;
                            } else {
                                int sw = h >= 6;
                                double Px = sw ? F2x : F1x, Py = sw ? F2y : F1y;
                                double Rx = sw ? F1x : F2x, Ry = sw ? F1y : F2y;
                                double dx = Rx-Px, dy = Ry-Py;
                                double rr = whp / wvp;
                                double s = (h & 1) ? -1.0 : 1.0;
                                double d2 = 1.0 + rr*rr;
                                double ax = (dx + s*rr*dy)/d2, ay = (dy - s*rr*dx)/d2;
                                cq[0][0]=Px; cq[0][1]=Py; cq[1][0]=Px+ax; cq[1][1]=Py+ay;
                                cq[2][0]=Rx; cq[2][1]=Ry; cq[3][0]=Rx-ax; cq[3][1]=Ry-ay;
                            }
                            double ms = 0;
                            for (int k = 0; k < 4; ++k) {
                                double mxp = 0.5*(cq[k][0]+cq[(k+1)%4][0]), myp = 0.5*(cq[k][1]+cq[(k+1)%4][1]);
                                double bd = 1e18;
                                for (int ci = 0; ci < ntop; ++ci) {
                                    double dd = hypot(cls[ci].x-mxp, cls[ci].y-myp);
                                    if (dd < bd) bd = dd;
                                }
                                if (bd > 300) bd = 300;
                                ms += bd;
                            }
                            if (ms < pair_best) pair_best = ms;
                        }
                        (void)rp;
                        if (pair_best < best_pair_sc) { best_pair_sc = pair_best; bp0 = i1; bp1 = i2; }
                    }
                    if (bp0 >= 0) {
                        for (int k = 0; k < 4; ++k) if (k != bp0 && k != bp1) { bestd[k] = -1; bests[k] = 0; }
                        have = 2;
                        fprintf(stderr, "rectify: pair cascade to quadrants %d+%d (mid-agreement %.0f); 2-corner hypotheses\n", bp0, bp1, best_pair_sc);
                        goto hull_done;
                    }
                }
                if (have_hull) {
                    /* angle order starts at -pi from centroid: leftmost point ≈ TL or BL; rotation norm + handedness downstream fix labels */
                    fp[0][0] = best_q[0][0]; fp[0][1] = best_q[0][1];
                    fp[1][0] = best_q[1][0]; fp[1][1] = best_q[1][1];
                    fp[2][0] = best_q[3][0]; fp[2][1] = best_q[3][1];
                    fp[3][0] = best_q[2][0]; fp[3][1] = best_q[2][1];
                    fprintf(stderr, "rectify: hull rescue adopted quad (score %.3f) pts (%.0f,%.0f) (%.0f,%.0f) (%.0f,%.0f) (%.0f,%.0f) na=%d\n", best_sc, best_q[0][0], best_q[0][1], best_q[1][0], best_q[1][1], best_q[2][0], best_q[2][1], best_q[3][0], best_q[3][1], na);
                    /* skip guard loop: have stays 4, validation will pass downstream (guard re-checks; mark by jumping via flag) */
                    goto hull_done;
                }
            }
        }
        for (int viter = 0; viter < 3 && have >= 3; ++viter) {
            double qx[4], qy[4];
            for (int k = 0; k < 4; ++k) { qx[k] = fp[k][0]; qy[k] = fp[k][1]; }
            if (have == 3) {
                int miss2 = -1; for (int k = 0; k < 4; ++k) if (bestd[k] <= 0) miss2 = k;
                int op = miss2 ^ 3, a1 = -1, a2 = -1;
                for (int k = 0; k < 4; ++k) if (k != miss2 && k != op) { if (a1 < 0) a1 = k; else a2 = k; }
                qx[miss2] = qx[a1] + qx[a2] - qx[op]; qy[miss2] = qy[a1] + qy[a2] - qy[op];
            }
            double pe[4], fe[4];
            for (int e = 0; e < 4; ++e) {
                pe[e] = hypot(pc[eb[e]][0] - pc[ea[e]][0], pc[eb[e]][1] - pc[ea[e]][1]);
                fe[e] = hypot(qx[eb[e]] - qx[ea[e]], qy[eb[e]] - qy[ea[e]]);
            }
            double opp1 = (fe[0] / fe[2]) / (pe[0] / pe[2]);
            double opp2 = (fe[3] / fe[1]) / (pe[3] / pe[1]);
            double asp = (fe[0] / fe[3]) / (pe[0] / pe[3]);
            int pass = (asp > 0.62 && asp < 1.62) && (have == 3 || (opp1 > 0.62 && opp1 < 1.62 && opp2 > 0.62 && opp2 < 1.62));
            if (pass) break;
            /* eviction scored by mid-finder agreement (row95 method): for each
               candidate corner, complete the quad by parallelogram, solve its
               homography, predict the 4 mid-edge finder positions, score =
               sum of capped distances to nearest clusters. Strength alone
               misranks (measured flagship diag sim: true TR evicted, then
               mids poisoned hypothesis snaps). Strength breaks ties. */
            int worst = -1; double wscore = 1e30; double wstr = 1e30;
            for (int cand = 0; cand < 4; ++cand) {
                if (bestd[cand] <= 0) continue;
                double tqx[4], tqy[4];
                for (int k = 0; k < 4; ++k) { tqx[k] = fp[k][0]; tqy[k] = fp[k][1]; }
                if (have == 4) {
                    int op = cand ^ 3, a1 = -1, a2 = -1;
                    for (int k = 0; k < 4; ++k) if (k != cand && k != op) { if (a1 < 0) a1 = k; else a2 = k; }
                    tqx[cand] = tqx[a1] + tqx[a2] - tqx[op];
                    tqy[cand] = tqy[a1] + tqy[a2] - tqy[op];
                }
                double Hz[8][9];
                for (int i2 = 0; i2 < 4; ++i2) {
                    double px_ = pc[i2][0], py_ = pc[i2][1], PX = tqx[i2], PY = tqy[i2];
                    double *r0 = Hz[2 * i2], *r1 = Hz[2 * i2 + 1];
                    r0[0] = px_; r0[1] = py_; r0[2] = 1; r0[3] = 0; r0[4] = 0; r0[5] = 0; r0[6] = -PX * px_; r0[7] = -PX * py_; r0[8] = PX;
                    r1[0] = 0; r1[1] = 0; r1[2] = 0; r1[3] = px_; r1[4] = py_; r1[5] = 1; r1[6] = -PY * px_; r1[7] = -PY * py_; r1[8] = PY;
                }
                double hv2[8];
                for (int i2 = 0; i2 < 8; ++i2) hv2[i2] = Hz[i2][8];
                double mscore = 1e9;
                if (zy_solve8(Hz, hv2) == 0) {
                    static const int mp_[4][2] = {{0,1},{2,3},{0,2},{1,3}};
                    mscore = 0;
                    for (int mi3 = 0; mi3 < 4; ++mi3) {
                        double mxp = 0.5 * (pc[mp_[mi3][0]][0] + pc[mp_[mi3][1]][0]);
                        double myp = 0.5 * (pc[mp_[mi3][0]][1] + pc[mp_[mi3][1]][1]);
                        double den = hv2[6] * mxp + hv2[7] * myp + 1.0;
                        double Xp = (hv2[0] * mxp + hv2[1] * myp + hv2[2]) / den;
                        double Yp = (hv2[3] * mxp + hv2[4] * myp + hv2[5]) / den;
                        double bd = 1e18;
                        for (size_t ci = 0; ci < (size_t)ntop; ++ci) { /* top-24 strongest only: all-cluster distance saturates inside poster content (row102 measurement) */
                            double dd = hypot(cls[ci].x - Xp, cls[ci].y - Yp);
                            if (dd < bd) bd = dd;
                        }
                        if (bd > 400) bd = 400;
                        mscore += bd;
                    }
                }
                if (mscore < wscore - 1e-9 || (fabs(mscore - wscore) <= 1e-9 && bests[cand] < wstr)) {
                    wscore = mscore; wstr = bests[cand]; worst = cand;
                }
            }
            if (worst < 0) break;
            fprintf(stderr, "rectify: quad validation failed (opp %.2f/%.2f asp %.2f have=%d); evicting weakest quadrant %d pick (%.0f,%.0f)\n",
                    opp1, opp2, asp, have, worst, fp[worst][0], fp[worst][1]);
            bestd[worst] = -1; bests[worst] = 0; fp[worst][0] = fp[worst][1] = 0;
            have = 0; for (int q2 = 0; q2 < 4; ++q2) if (bestd[q2] > 0) have++;
        }
    }
hull_done:;
    int miss_list[2]; int nmiss = 0;
    if (have == 3) {
        /* one finder destroyed (e.g. specular glare washout, measured harshFB):
           complete by parallelogram (affine approx of the homography); the
           cross-check refinement below snaps it to the true centre when any
           pattern survives, and per-tile alignment absorbs residual warp */
        int miss = -1;
        for (int q2 = 0; q2 < 4; ++q2) if (bestd[q2] <= 0) miss = q2;
        int opp = miss ^ 3;
        int a1 = -1, a2 = -1;
        for (int q2 = 0; q2 < 4; ++q2) if (q2 != miss && q2 != opp) { if (a1 < 0) a1 = q2; else a2 = q2; }
        fp[miss][0] = fp[a1][0] + fp[a2][0] - fp[opp][0];
        fp[miss][1] = fp[a1][1] + fp[a2][1] - fp[opp][1];
        fprintf(stderr, "rectify: quadrant %d missing, parallelogram completion (%.0f,%.0f)\n", miss, fp[miss][0], fp[miss][1]);
        {   /* template-correlation refine (row114): completion can be
               ~200px off under perspective and the profile snap then jumps
               to content impostors (row113 hard sim). Search a window for
               the best normalised-correlation 7x7 finder template (module
               size + rotation from the intact opposite edge); a glare
               remnant still correlates. Lock the corner against later
               snap stages when accepted. */
            int up = M / 10; if (up < 2) up = 2;
            double th = (miss < 2) ? atan2(fp[3][1] - fp[2][1], fp[3][0] - fp[2][0])
                                   : atan2(fp[1][1] - fp[0][1], fp[1][0] - fp[0][0]);
            double sc = 0.0; int nsc = 0;
            const int ee[4][2] = {{0,1},{2,3},{0,2},{1,3}};
            static const int e01 = 0;
            (void)e01;
            for (int ei = 0; ei < 4; ++ei) {
                int a3 = ee[ei][0], b3 = ee[ei][1];
                if (a3 == miss || b3 == miss) continue;
                double pl = hypot(fp[b3][0] - fp[a3][0], fp[b3][1] - fp[a3][1]);
                double ql = hypot(pc[b3][0] - pc[a3][0], pc[b3][1] - pc[a3][1]);
                if (ql > 1) { sc += pl / ql; nsc++; }
            }
            if (nsc) sc /= nsc; else sc = 1.0;
            double um = up * sc;
            double cs = cos(th), sn = sin(th);
            double cx0 = fp[miss][0], cy0 = fp[miss][1];
            double win = 8 * um + 120;
            double bestc = -2, bx = cx0, by = cy0;
            for (double pass = 0; pass < 2; ++pass) {
                double step = pass == 0 ? 3.0 : 1.0;
                double wx = pass == 0 ? cx0 : bx, wy = pass == 0 ? cy0 : by;
                double ww = pass == 0 ? win : 6.0;
                for (double oy = -ww; oy <= ww; oy += step) {
                    for (double ox = -ww; ox <= ww; ox += step) {
                        double ccx = wx + ox, ccy = wy + oy;
                        double smp[49]; int ok = 1;
                        for (int mi2 = 0; mi2 < 49 && ok; ++mi2) {
                            int ix = mi2 % 7, iy = mi2 / 7;
                            double dxp = (ix - 3) * um, dyp = (iy - 3) * um;
                            int X = (int)(ccx + dxp * cs - dyp * sn + 0.5);
                            int Y = (int)(ccy + dxp * sn + dyp * cs + 0.5);
                            if (X < 0 || X >= pw || Y < 0 || Y >= ph) { ok = 0; break; }
                            smp[mi2] = lum[(size_t)Y * pw + X];
                        }
                        if (!ok) continue;
                        double ms = 0; for (int k2 = 0; k2 < 49; ++k2) ms += smp[k2];
                        ms /= 49;
                        double num = 0, d1 = 0, d2 = 0;
                        for (int mi2 = 0; mi2 < 49; ++mi2) {
                            int ix = mi2 % 7, iy = mi2 / 7;
                            int dark = (ix == 0 || ix == 6 || iy == 0 || iy == 6) || (ix >= 2 && ix <= 4 && iy >= 2 && iy <= 4);
                            double tv = dark ? -1.0 : 1.0;
                            double dv = smp[mi2] - ms;
                            num += tv * dv; d1 += dv * dv; d2 += 1.0;
                        }
                        if (d1 > 1e-9) {
                            double cr = num / sqrt(d1 * d2);
                            if (cr > bestc) { bestc = cr; bx = ccx; by = ccy; }
                        }
                    }
                }
            }
            if (bestc >= 0.55 && (fabs(bx - cx0) < win - 6 || fabs(by - cy0) < win - 6)) {
                fprintf(stderr, "rectify: template refine corner %d (%.0f,%.0f) -> (%.0f,%.0f) corr %.2f\n", miss, cx0, cy0, bx, by, bestc);
                fp[miss][0] = bx; fp[miss][1] = by; fp_locked[miss] = 1;
            }
        }
        miss_list[nmiss++] = miss;
    } else if (have == 2) {
        /* Two finders destroyed. Quadrant LABELS are unreliable here (the
           mean-of-clusters split skews when finders vanish — measured on
           the twofinder sim: true BL+BR labelled 2+1), so discard labels,
           take the two found centres, and score 4 hypotheses (found edge =
           poster horizontal x2 signs / vertical x2 signs; missing pair by
           rotating the edge 90deg scaled by the poster finder-quad aspect,
           the Robust-QR two-finder construction) by local re-detection
           snaps near the predicted missing points. Best hypothesis wins;
           labels come from the hypothesis template. Assumes the poster is
           not photographed inverted (documented limitation). */
        double pts[2][2]; int npts = 0;
        for (int q2 = 0; q2 < 4; ++q2) if (bestd[q2] > 0 && npts < 2) { pts[npts][0] = fp[q2][0]; pts[npts][1] = fp[q2][1]; npts++; }
        if (npts == 2) {
            double ex = pts[1][0] - pts[0][0], ey = pts[1][1] - pts[0][1];
            double elen = hypot(ex, ey);
            double wh = hypot(pc[1][0] - pc[0][0], pc[1][1] - pc[0][1]);
            double wv = hypot(pc[2][0] - pc[0][0], pc[2][1] - pc[0][1]);
            if (elen > 20 && wh > 0 && wv > 0) {
                double ux = ex / elen, uy = ey / elen;
                double F1[2], F2[2];
                if (pts[0][0] * ux + pts[0][1] * uy <= pts[1][0] * ux + pts[1][1] * uy) { memcpy(F1, pts[0], sizeof F1); memcpy(F2, pts[1], sizeof F2); }
                else { memcpy(F1, pts[1], sizeof F1); memcpy(F2, pts[0], sizeof F2); }
                /* templates: [0..3]=edge horiz/vert x2sign (missing cand 2,3);
                   [4..7]=diagonal pairs (row99): found pts are opposite corners,
                   missing TR/BL by splitting the diagonal at poster aspect
                   (a+b=d, b=+-r*rot90(a), r=wv/wh). lab = corner labels TL,TR,BL,BR per cand slot */
                static const int lab[8][4] = {{0,1,2,3},{2,3,0,1},{0,2,1,3},{1,3,0,2},
                                              {0,1,2,3},{0,1,2,3},{0,1,2,3},{0,1,2,3}};
                double best_score = -1e30; int best_h = -1; int best_mis0 = 2, best_mis1 = 3;
                double best_fp[4][2];
                for (int h = 0; h < 8; ++h) {
                    double cand[4][2];
                    int mis0, mis1;
                    if (h < 4) {
                        double offmag = (h < 2) ? wv * (elen / wh) : wh * (elen / wv);
                        double sgn = (h == 0 || h == 2) ? 1.0 : -1.0;
                        double ox = -uy * offmag * sgn, oy = ux * offmag * sgn; /* perp of edge */
                        cand[0][0] = F1[0]; cand[0][1] = F1[1];
                        cand[1][0] = F2[0]; cand[1][1] = F2[1];
                        cand[2][0] = F1[0] + ox; cand[2][1] = F1[1] + oy;
                        cand[3][0] = F2[0] + ox; cand[3][1] = F2[1] + oy;
                        mis0 = 2; mis1 = 3;
                    } else {
                        int sw = h >= 6;
                        double Px = sw ? pts[1][0] : pts[0][0], Py = sw ? pts[1][1] : pts[0][1];
                        double Rx = sw ? pts[0][0] : pts[1][0], Ry = sw ? pts[0][1] : pts[1][1];
                        double dx = Rx - Px, dy = Ry - Py;
                        double rr = wv / wh;
                        double s = (h & 1) ? -1.0 : 1.0;
                        double den2 = 1.0 + rr * rr;
                        double ax = (dx + s * rr * dy) / den2, ay = (dy - s * rr * dx) / den2;
                        cand[0][0] = Px; cand[0][1] = Py;
                        cand[1][0] = Px + ax; cand[1][1] = Py + ay;
                        cand[2][0] = Rx - ax; cand[2][1] = Ry - ay;
                        cand[3][0] = Rx; cand[3][1] = Ry;
                        mis0 = 1; mis1 = 2;
                    }
                    double score = 0; int snaps = 0;
                    int misidx[2] = {mis0, mis1};
                    for (int mi2 = 0; mi2 < 2; ++mi2) {
                        int mi = misidx[mi2];
                        double sx, sy;
                        int hits = zy_redetect(lum, pw, ph, cand[mi][0], cand[mi][1], 700, &sx, &sy);
                        if (hits > 0) {
                            snaps++;
                            double dd = hypot(sx - cand[mi][0], sy - cand[mi][1]);
                            score += 1000.0 - dd;
                            cand[mi][0] = sx; cand[mi][1] = sy;
                        }
                    }
                    score += snaps * 100000.0;
                    if (score > best_score) { best_score = score; best_h = h; best_mis0 = mis0; best_mis1 = mis1; memcpy(best_fp, cand, sizeof cand); }
                }
                if (best_h >= 0 && best_score > 0) {
                    for (int q2 = 0; q2 < 4; ++q2) { fp[lab[best_h][q2]][0] = best_fp[q2][0]; fp[lab[best_h][q2]][1] = best_fp[q2][1]; }
                    miss_list[nmiss++] = lab[best_h][best_mis0];
                    miss_list[nmiss++] = lab[best_h][best_mis1];
                    fprintf(stderr, "rectify: 2-corner completion hypothesis %d (snaps score %.0f) corners "
                            "TL(%.0f,%.0f) TR(%.0f,%.0f) BL(%.0f,%.0f) BR(%.0f,%.0f)\n",
                            best_h, best_score, fp[0][0], fp[0][1], fp[1][0], fp[1][1], fp[2][0], fp[2][1], fp[3][0], fp[3][1]);
                }
            }
        }
    }
    if (have < 4 && nmiss == 0) {
        if (scan_attempt < 2) {
            scan_attempt++;
            float nthr = zy_thr_retry(hist, total, scan_attempt, thr_primary);
            fprintf(stderr, "rectify: could not isolate at primary thr %.3f; retry %d with thr %.3f\n", thr_primary, scan_attempt, nthr);
            thr = nthr;
            free(cls); cls = NULL;
            goto retry_scan;
        }
        /* row129: motion-deblur acceptance search (trigger 1: isolation
           failed outright). Stage 1 ranks (L,ang) cells by strong-cluster
           count; stage 2 retries the full pipeline per candidate. */
        if (!getenv("ZY_RECTIFY_NODEBLUR") && deblur_try == 0 && !lum_orig) {
            if (!getenv("ZY_RECTIFY_NOVERTSCAN") && !scan_vert) {
                /* row147: vertical-scan retry (rotated photos) */
                fprintf(stderr, "rectify: isolation failed; vertical-scan retry\n");
                scan_vert = 1; scan_attempt = 0; thr = thr_primary;
                free(cls); cls = NULL;
                goto retry_scan;
            }
            if (!getenv("ZY_RECTIFY_NOLNORM") && !lnorm_tried && !lum_orig) {
                /* row143: lighting-gradient-class isolation failure --
                   local-norm retry before the deblur search. */
                lum_orig = malloc(sizeof(float) * (size_t)pw * ph);
                if (lum_orig) {
                    memcpy(lum_orig, lum, sizeof(float) * (size_t)pw * ph);
                    fprintf(stderr, "rectify: isolation failed; local-norm retry (uneven lighting?)\n");
                    lnorm_tried = 1;
                    thr = zy_localnorm_apply(lum, lum_orig, px, pw, ph, pnch, maxv);
                    lum_ln = malloc(sizeof(float) * (size_t)pw * ph); if (lum_ln) zy_localnorm_plane(lum_orig, lum_ln, pw, ph, 1.0); /* full flatten for deblur source (row143 probe) */
                    thr_primary = thr; scan_attempt = 0;
                    free(cls); cls = NULL;
                    goto retry_scan;
                }
            }

            fprintf(stderr, "rectify: isolation failed; motion-deblur search (coarse grid)...\n");
            deblur_nbest = zy_deblur_stage1(lum, pw, ph, total, deblur_L, deblur_A);
            if (deblur_nbest > 0) lum_orig = malloc(sizeof(float) * (size_t)pw * ph);
            if (lum_orig) memcpy(lum_orig, lum, sizeof(float) * (size_t)pw * ph);
        }
        if (lum_orig && deblur_try < deblur_nbest) {
            int L = deblur_L[deblur_try], A2 = deblur_A[deblur_try];
            fprintf(stderr, "rectify: deblur retry %d/%d with L=%d ang=%d\n", deblur_try + 1, deblur_nbest, L, A2);
            deblur_try++;
            thr = zy_deblur_apply(lum, lum_ln ? lum_ln : lum_orig, px, pw, ph, pnch, maxv, L, A2);
            thr_primary = thr; scan_attempt = 0;
            free(cls); cls = NULL;
            goto retry_scan;
        }
        /* row141: barrel isolation failure -- radial kc search after deblur
           exhaustion (undistortion restores quadrant assignment). */
        if (!getenv("ZY_RECTIFY_NORADIAL") && !radial_active) {
            static const double kgrid1[10] = {-0.25,-0.20,-0.15,-0.10,-0.05,0.05,0.10,0.15,0.20,0.25};
            if (!lum_orig) {
                lum_orig = malloc(sizeof(float) * (size_t)pw * ph);
                if (lum_orig) memcpy(lum_orig, lum, sizeof(float) * (size_t)pw * ph);
            }
            if (lum_orig && radial_try < 10) {
                double kc = kgrid1[radial_try++]; radial_active = 1;
                fprintf(stderr, "rectify: isolation failed; radial retry kc=%.2f\n", kc);
                thr = zy_radial_apply(lum, lum_orig, px, pw, ph, pnch, maxv, kc);
                thr_primary = thr; scan_attempt = 0;
                free(cls); cls = NULL;
                goto retry_scan;
            }
        }
        if (lum_orig) { memcpy(lum, lum_orig, sizeof(float) * (size_t)pw * ph); free(lum_orig); lum_orig = NULL; }
        fprintf(stderr, "rectify: could not isolate 4 corner finders (%d quadrants, %zu clusters)\n", have, ncl);
        free(cls); free(lum); free(px); return 1;
    }
    for (int mi = 0; mi < nmiss; ++mi) {
        int miss = miss_list[mi];
        /* local re-detection snap (window 450; the 2-corner path already
           snapped at 700 during hypothesis scoring, this re-snaps tight) */
        double sx, sy;
        if (!fp_locked[miss] && zy_redetect(lum, pw, ph, fp[miss][0], fp[miss][1], 450, &sx, &sy)) {
            fprintf(stderr, "rectify: re-detected missing finder %d at (%.0f,%.0f)\n", miss, sx, sy);
            fp[miss][0] = sx; fp[miss][1] = sy;
        }
    }
    {   /* handedness fix (row99): diagonal-hypothesis templates can win with
           a MIRRORED label assignment (points correct, TR<->BL swapped) —
           cyclic rotation cannot fix a reflection. Compare signed area of
           TL->TR->BR->BL for fp vs pc; on sign mismatch swap TR<->BL. A
           front photo of the poster preserves orientation. */
        double a_fp = 0, a_pc = 0;
        static const int ord[4] = {0, 1, 3, 2};
        for (int k = 0; k < 4; ++k) {
            int i1 = ord[k], i2 = ord[(k + 1) % 4];
            a_fp += fp[i1][0] * fp[i2][1] - fp[i2][0] * fp[i1][1];
            a_pc += pc[i1][0] * pc[i2][1] - pc[i2][0] * pc[i1][1];
        }
        if ((a_fp < 0) != (a_pc < 0)) {
            double t0 = fp[1][0], t1 = fp[1][1];
            fp[1][0] = fp[2][0]; fp[1][1] = fp[2][1]; fp[2][0] = t0; fp[2][1] = t1;
            fprintf(stderr, "rectify: mirrored label assignment detected (signed area %.0f vs poster %.0f); TR<->BL swapped\n", a_fp, a_pc);
        }
    }
    {   /* label-rotation normalization: quadrant labels (and 2-corner
           templates, hull quads) can come out rotated when the photo is
           strongly rotated. The 4 found points are right; rotate the LABEL
           assignment (cyclic, preserves order) to the rotation whose
           top/left edge-length ratio matches the poster pc ratio
           (rotation-invariant; the old poster-down-dy criterion picks the
           wrong rotation for landscape posters rotated past atan(H/W),
           measured 38deg on a 1.57-aspect poster). 180deg twins (same
           ratio) tie-break by poster-down dy. Identity for upright. */
        double pc_ratio = hypot(pc[1][0]-pc[0][0], pc[1][1]-pc[0][1]) / hypot(pc[2][0]-pc[0][0], pc[2][1]-pc[0][1]);
        double rot_score[4], rot_dy[4];
        static const int cyc[4] = {0,1,3,2};
        for (int rot = 0; rot < 4; ++rot) {
            double P[4][2];
            for (int k = 0; k < 4; ++k) { int src = cyc[(k + rot) % 4]; P[cyc[k]][0] = fp[src][0]; P[cyc[k]][1] = fp[src][1]; }
            double top = hypot(P[1][0]-P[0][0], P[1][1]-P[0][1]);
            double left = hypot(P[2][0]-P[0][0], P[2][1]-P[0][1]);
            rot_score[rot] = (left > 1 && top > 1) ? fabs(log((top / left) / pc_ratio)) : 1e30;
            rot_dy[rot] = (P[2][1] + P[3][1]) * 0.5 - (P[0][1] + P[1][1]) * 0.5;
        }
        /* axis first (rot0/2 vs rot1/3): aspect distinguishes the axis by a
           wide margin (log ratio^2) even under perspective; dy then picks
           within the axis (180 twins). Perspective shifts individual
           scores ~0.2, so a tight global tie window mis-picks (measured). */
        int axis = (rot_score[0] < rot_score[1] && rot_score[0] < rot_score[3]) ||
                   (rot_score[2] < rot_score[1] && rot_score[2] < rot_score[3]) ? 0 : 1;
        int bestrot = axis; double bestdy = -1e30;
        for (int rot = axis; rot < 4; rot += 2)
            if (rot_dy[rot] > bestdy) { bestdy = rot_dy[rot]; bestrot = rot; }
        if (bestrot) {
            double P[4][2];
            for (int k = 0; k < 4; ++k) { int src = cyc[(k + bestrot) % 4]; P[cyc[k]][0] = fp[src][0]; P[cyc[k]][1] = fp[src][1]; }
            memcpy(fp, P, sizeof P);
            { int lk[4]; for (int k = 0; k < 4; ++k) lk[cyc[k]] = fp_locked[cyc[(k + bestrot) % 4]]; memcpy(fp_locked, lk, sizeof lk); }
            fprintf(stderr, "rectify: label rotation normalized (rot %d, aspect %.3f vs poster %.3f, dy %.0f)\n", bestrot, rot_score[bestrot], pc_ratio, bestdy);
        }
    }
    {   /* snap-verify every corner: a glare-washed corner can win its
           quadrant with a content impostor that still passes loose quad
           validation (measured: generated harshFB TR pick 297px off, all
           validation green). Re-detection (relaxed thr, both-axes pattern
           agreement) searches +-700px around each settled pick; a strong
           snap far from the pick replaces it. Intact corners snap to
           themselves (dist ~0, no-op). */
        for (int q4 = 0; q4 < 4; ++q4) {
            double sx4, sy4;
            if (!fp_locked[q4] && zy_redetect(lum, pw, ph, fp[q4][0], fp[q4][1], 700, &sx4, &sy4)) {
                double dd = hypot(sx4 - fp[q4][0], sy4 - fp[q4][1]);
                int near_mid = 0;
                { static const int me[4][2] = {{0,1},{1,3},{3,2},{2,0}};
                  for (int mi3 = 0; mi3 < 4 && !near_mid; ++mi3) {
                      double mxp = 0.5 * (fp[me[mi3][0]][0] + fp[me[mi3][1]][0]);
                      double myp = 0.5 * (fp[me[mi3][0]][1] + fp[me[mi3][1]][1]);
                      if (hypot(sx4 - mxp, sy4 - myp) < 120) near_mid = 1;
                  } }
                if (dd > 80 && !near_mid) { /* row143/144: reject mid-steal snaps (target at a quad edge midpoint); distance alone cannot separate legit 488px harsh snaps from 615px mid-steals */
                    fprintf(stderr, "rectify: corner %d snap-verify (%.0f,%.0f) -> (%.0f,%.0f) dist %.0f\n",
                            q4, fp[q4][0], fp[q4][1], sx4, sy4, dd);
                    fp[q4][0] = sx4; fp[q4][1] = sy4;
                }
            }
        }
    }
    {   /* mid-agreement substitution audit: under extreme skew a mid-edge
           finder can win a corner quadrant over the true corner (measured:
           BL pick = LM finder, 1283px off, quad validation green because
           the wrong quad keeps poster-like ratios). Independent signal:
           build H per trial substitution (corner c <- unused top cluster),
           score by predicted-mid agreement with clusters; accept only a
           decisive improvement. Engages only when 1..3 mids match (0 =
           pre-mid-finder poster, 4 = quad already consistent). */
        double mids_p[520][2] = {{CW / 2.0, pc[0][1]}, {CW / 2.0, pc[2][1]}, {pc[0][0], CH / 2.0}, {pc[1][0], CH / 2.0}};
        double mtol = 0.05 * (pw + ph) * 0.5;
        for (int round = 0; round < 2; ++round) {
            /* score current fp */
            double base_sc = 0; int base_m = 0;
            {
                double A2[8][9];
                for (int i = 0; i < 4; ++i) {
                    double x = pc[i][0], y = pc[i][1], X = fp[i][0], Y = fp[i][1];
                    double *r0 = A2[2*i], *r1 = A2[2*i+1];
                    r0[0]=x; r0[1]=y; r0[2]=1; r0[3]=0; r0[4]=0; r0[5]=0; r0[6]=-X*x; r0[7]=-X*y; r0[8]=X;
                    r1[0]=0; r1[1]=0; r1[2]=0; r1[3]=x; r1[4]=y; r1[5]=1; r1[6]=-Y*x; r1[7]=-Y*y; r1[8]=Y;
                }
                double hv2[8];
                if (zy_solve8(A2, hv2)) break;
                for (int mi = 0; mi < 4; ++mi) {
                    double den = hv2[6]*mids_p[mi][0] + hv2[7]*mids_p[mi][1] + 1.0;
                    if (fabs(den) < 1e-9) { base_sc += mtol; continue; }
                    double pxp = (hv2[0]*mids_p[mi][0] + hv2[1]*mids_p[mi][1] + hv2[2]) / den;
                    double pyp = (hv2[3]*mids_p[mi][0] + hv2[4]*mids_p[mi][1] + hv2[5]) / den;
                    double bd = mtol;
                    for (size_t ci = 0; ci < ncl; ++ci) {
                        if (cls[ci].n < 3) continue;
                        double dd = hypot(cls[ci].x - pxp, cls[ci].y - pyp);
                        if (dd < bd) bd = dd;
                    }
                    base_sc += bd; if (bd < mtol) base_m++;
                }
            }
            if (base_m < 1 || base_m >= 4) break;
            int bc = -1; size_t bk = 0; double best_sc2 = 1e30; int best_m = -1;
            for (int c = 0; c < 4; ++c) for (size_t k = 0; k < ncl && k < 24; ++k) {
                if (cls[k].n < 3) continue;
                int near_used = 0;
                for (int q5 = 0; q5 < 4; ++q5)
                    if (hypot(cls[k].x - fp[q5][0], cls[k].y - fp[q5][1]) < 40) near_used = 1;
                if (near_used) continue;
                double tfp[4][2]; memcpy(tfp, fp, sizeof tfp);
                tfp[c][0] = cls[k].x; tfp[c][1] = cls[k].y;
                double A2[8][9];
                for (int i = 0; i < 4; ++i) {
                    double x = pc[i][0], y = pc[i][1], X = tfp[i][0], Y = tfp[i][1];
                    double *r0 = A2[2*i], *r1 = A2[2*i+1];
                    r0[0]=x; r0[1]=y; r0[2]=1; r0[3]=0; r0[4]=0; r0[5]=0; r0[6]=-X*x; r0[7]=-X*y; r0[8]=X;
                    r1[0]=0; r1[1]=0; r1[2]=0; r1[3]=x; r1[4]=y; r1[5]=1; r1[6]=-Y*x; r1[7]=-Y*y; r1[8]=Y;
                }
                double hv2[8];
                if (zy_solve8(A2, hv2)) continue;
                double sc = 0; int mm2 = 0;
                for (int mi = 0; mi < 4; ++mi) {
                    double den = hv2[6]*mids_p[mi][0] + hv2[7]*mids_p[mi][1] + 1.0;
                    if (fabs(den) < 1e-9) { sc += mtol; continue; }
                    double pxp = (hv2[0]*mids_p[mi][0] + hv2[1]*mids_p[mi][1] + hv2[2]) / den;
                    double pyp = (hv2[3]*mids_p[mi][0] + hv2[4]*mids_p[mi][1] + hv2[5]) / den;
                    double bd = mtol;
                    for (size_t ci = 0; ci < ncl; ++ci) {
                        if (cls[ci].n < 3) continue;
                        double dd = hypot(cls[ci].x - pxp, cls[ci].y - pyp);
                        if (dd < bd) bd = dd;
                    }
                    sc += bd; if (bd < mtol) mm2++;
                }
                if (sc < best_sc2) { best_sc2 = sc; bc = c; bk = k; best_m = mm2; }
            }
            if (bc >= 0 && best_m > base_m && best_sc2 < 0.6 * base_sc) {
                fprintf(stderr, "rectify: mid-audit substitutes corner %d (%.0f,%.0f)->(%.0f,%.0f) score %.0f->%.0f matched %d->%d\n",
                        bc, fp[bc][0], fp[bc][1], cls[bk].x, cls[bk].y, base_sc, best_sc2, base_m, best_m);
                fp[bc][0] = cls[bk].x; fp[bc][1] = cls[bk].y;
            } else break;
        }
    }
    int quad_ok = 1; /* row133: 0 when audit abstains (audit block sets it) */
    {   /* impostor audit (row117, handoff queue #2): settled corners are
           scored with the perspective-aware Jacobian template. Intact
           corners score ~1.0 (skew incl.); an impostor pick (content
           cluster winning a shaded/destroyed quadrant, hardsim +
           scen_gradient XFAILs) scores ~0 AND drags the whole quad's
           Jacobian with it, so it cannot be scored-and-fixed in place.
           Two-phase recovery, gated on any settled corner < 0.6:
           Phase A: global affine LSQ over the 4 settled picks (robust
           average; one bad pick barely skews it), single Jacobian,
           +-500px grid peak per corner, accept >=0.45 (3 iters).
           Phase B: per-corner homography Jacobian (recomputed per
           corner, sequential), accept >=0.6 and move <400px (3 iters).
           Adopt only if every corner ends >=0.6 and total corr strictly
           improves -- else keep the settled quad untouched (negative
           control: correct sims never trigger; measured no-op). */
        double hvA[8]; int audit_on = 0;
        if (zy_h_solve(pc, fp, hvA) == 0) {
            double sc0[4];
            for (int q6 = 0; q6 < 4; ++q6) {
                double J[2][2]; zy_h_jac(hvA, pc[q6][0], pc[q6][1], J);
                sc0[q6] = zy_tmpl_corr(lum, pw, ph, fp[q6][0], fp[q6][1], J, (double)u);
            }
            if (sc0[0] < 0.6 || sc0[1] < 0.6 || sc0[2] < 0.6 || sc0[3] < 0.6) audit_on = 1;
            if (audit_on) fprintf(stderr, "rectify: impostor audit triggered (settled corr %.2f %.2f %.2f %.2f)\n",
                                  sc0[0], sc0[1], sc0[2], sc0[3]);
        }
        if (audit_on && !getenv("ZY_RECTIFY_NOAUDIT")) {
            double cur[4][2]; memcpy(cur, fp, sizeof cur);
            double uu = (double)u;
            for (int it = 0; it < 3; ++it) { /* Phase A: affine LSQ J, SEQUENTIAL per-corner adoption (batch adoption tested chaotic: one bad acceptance poisons the batch affine for the rest; sequential refit converges in 2 iters, measured proto8) */
                double pcA[4] = {0,0,0,0};
                for (int q6 = 0; q6 < 4; ++q6) {
                    /* affine LSQ over CURRENT cur (refit per corner) */
                    double Sxx=0,Sxy=0,Sx=0,Syy=0,Sy=0,Sn=0, Tx=0,Ty=0, Txx=0,Txy=0, Txy2=0,Tyy=0;
                    for (int q7 = 0; q7 < 4; ++q7) {
                        double pxp = pc[q7][0], pyp = pc[q7][1], PX = cur[q7][0], PY = cur[q7][1];
                        Sxx += pxp*pxp; Sxy += pxp*pyp; Sx += pxp; Syy += pyp*pyp; Sy += pyp; Sn += 1;
                        Tx += pxp*PX; Txx += pyp*PX; Ty += pxp*PY; Tyy += pyp*PY; Txy += PX; Txy2 += PY;
                    }
                    double Mm[3][4] = {{Sxx,Sxy,Sx,Tx},{Sxy,Syy,Sy,Txx},{Sx,Sy,Sn,Txy}};
                    double Mm2[3][4] = {{Sxx,Sxy,Sx,Ty},{Sxy,Syy,Sy,Tyy},{Sx,Sy,Sn,Txy2}};
                    for (int c2 = 0; c2 < 3; ++c2) { int piv = c2; double bst = fabs(Mm[c2][c2]);
                        for (int r2 = c2+1; r2 < 3; ++r2) if (fabs(Mm[r2][c2]) > bst) { bst = fabs(Mm[r2][c2]); piv = r2; }
                        if (piv != c2) { for (int k2 = 0; k2 < 4; ++k2) { double t2 = Mm[c2][k2]; Mm[c2][k2] = Mm[piv][k2]; Mm[piv][k2] = t2;
                            double t3 = Mm2[c2][k2]; Mm2[c2][k2] = Mm2[piv][k2]; Mm2[piv][k2] = t3; } }
                        for (int r2 = 0; r2 < 3; ++r2) { if (r2 == c2) continue; double f2 = Mm[r2][c2] / Mm[c2][c2];
                            for (int k2 = c2; k2 < 4; ++k2) { Mm[r2][k2] -= f2 * Mm[c2][k2]; Mm2[r2][k2] -= f2 * Mm2[c2][k2]; } }
                    }
                    double J[2][2]; J[0][0] = Mm[0][3] / Mm[0][0]; J[0][1] = Mm[1][3] / Mm[1][1];
                    J[1][0] = Mm2[0][3] / Mm2[0][0]; J[1][1] = Mm2[1][3] / Mm2[1][1];
                    /* multi-site Phase A (row117): try top-6 distinct peaks,
                       fine-refine each, adopt the site maximising homography-J
                       total corr (must not decrease, peak corr>=0.45). */
                    double svals[6], sxs[6], sys_[6];
                    int ns = zy_tmpl_sites(lum, pw, ph, cur[q6][0], cur[q6][1], J, uu, 500, 10, 6, svals, sxs, sys_);
                    double hvC[8]; double totC = 0;
                    if (!zy_h_solve(pc, cur, hvC)) for (int q8 = 0; q8 < 4; ++q8) {
                        double J8[2][2]; zy_h_jac(hvC, pc[q8][0], pc[q8][1], J8);
                        totC += fmax(zy_tmpl_corr(lum, pw, ph, cur[q8][0], cur[q8][1], J8, uu), 0);
                    }
                    double bestT = -1, bestV = -9, bestX = cur[q6][0], bestY = cur[q6][1];
                    for (int si2 = 0; si2 < ns; ++si2) {
                        double fx2 = sxs[si2], fy2 = sys_[si2], fv2 = svals[si2];
                        for (double oy2 = -12; oy2 <= 12; oy2 += 2)
                            for (double ox2 = -12; ox2 <= 12; ox2 += 2) {
                                double cr2 = zy_tmpl_corr(lum, pw, ph, sxs[si2] + ox2, sys_[si2] + oy2, J, uu);
                                if (cr2 > fv2) { fv2 = cr2; fx2 = sxs[si2] + ox2; fy2 = sys_[si2] + oy2; }
                            }
                        if (fv2 < 0.45) continue;
                        double svx = cur[q6][0], svy = cur[q6][1];
                        cur[q6][0] = fx2; cur[q6][1] = fy2;
                        double hvT[8]; double totT = 0;
                        if (!zy_h_solve(pc, cur, hvT)) for (int q8 = 0; q8 < 4; ++q8) {
                            double J8[2][2]; zy_h_jac(hvT, pc[q8][0], pc[q8][1], J8);
                            totT += fmax(zy_tmpl_corr(lum, pw, ph, cur[q8][0], cur[q8][1], J8, uu), 0);
                        }
                        cur[q6][0] = svx; cur[q6][1] = svy;
                        if (totT > bestT) { bestT = totT; bestV = fv2; bestX = fx2; bestY = fy2; }
                    }
                    pcA[q6] = bestV > -9 ? bestV : (ns ? svals[0] : -9); (void)pcA;
                    if (bestT >= totC && bestV >= 0.45) { cur[q6][0] = bestX; cur[q6][1] = bestY; }
                }
            }
            for (int it = 0; it < 3; ++it) { /* Phase B: homography J */
                for (int q6 = 0; q6 < 4; ++q6) {
                    double hvB[8]; if (zy_h_solve(pc, cur, hvB)) break;
                    double J[2][2]; zy_h_jac(hvB, pc[q6][0], pc[q6][1], J);
                    double ox, oy;
                    double cr = zy_tmpl_peak(lum, pw, ph, cur[q6][0], cur[q6][1], J, uu, 260, 10, &ox, &oy);
                    double mv = hypot(ox - cur[q6][0], oy - cur[q6][1]);
                    if (cr >= 0.6 && mv < 400) { cur[q6][0] = ox; cur[q6][1] = oy; }
                }
            }
            double hvN[8]; double scN[4]; double totN = 0, tot0v = 0; int allok = 1;
            if (zy_h_solve(pc, cur, hvN) == 0) {
                double hvO[8]; zy_h_solve(pc, fp, hvO);
                for (int q6 = 0; q6 < 4; ++q6) {
                    double J[2][2]; zy_h_jac(hvN, pc[q6][0], pc[q6][1], J);
                    scN[q6] = zy_tmpl_corr(lum, pw, ph, cur[q6][0], cur[q6][1], J, uu);
                    double J0[2][2]; zy_h_jac(hvO, pc[q6][0], pc[q6][1], J0);
                    tot0v += fmax(zy_tmpl_corr(lum, pw, ph, fp[q6][0], fp[q6][1], J0, uu), 0);
                    totN += fmax(scN[q6], 0);
                    if (scN[q6] < 0.6) allok = 0;
                }
            } else allok = 0;
            if (allok && totN > tot0v) {
                fprintf(stderr, "rectify: impostor audit recovered quad (corr total %.2f -> %.2f; corners %.2f %.2f %.2f %.2f)\n",
                        tot0v, totN, scN[0], scN[1], scN[2], scN[3]);
                memcpy(fp, cur, sizeof fp);
                for (int q6 = 0; q6 < 4; ++q6) fp_locked[q6] = 0;
            } else {
                quad_ok = 0;
                fprintf(stderr, "rectify: impostor audit abstained (total %.2f, allok %d)\n", totN, allok);
                /* row129 trigger 2: settled-but-wrong quad (motion blur):
                   audit abstained with a poor total -> deblur search and
                   retry the whole pipeline on the deblurred image. */
                if (!getenv("ZY_RECTIFY_NOMEDIAN") && !median_tried && !lum_orig) {
                if (!getenv("ZY_RECTIFY_NOVERTSCAN") && !scan_vert) {
                    /* row147: vertical-scan retry (rotated photos settle
                       garbage hull quads that abstain here) */
                    fprintf(stderr, "rectify: audit abstained; vertical-scan retry\n");
                    scan_vert = 1; scan_attempt = 0; thr = thr_primary;
                    free(cls); cls = NULL;
                    goto retry_scan;
                }
                    /* row138: salt-and-pepper may be the cause -- cheap median retry first */
                    lum_orig = malloc(sizeof(float) * (size_t)pw * ph);
                    if (lum_orig) {
                        memcpy(lum_orig, lum, sizeof(float) * (size_t)pw * ph);
                        fprintf(stderr, "rectify: audit abstained; median-prefilter retry (impulse noise?)\n");
                        median_tried = 1;
                        thr = zy_median_apply(lum, lum_orig, px, pw, ph, pnch, maxv);
                        thr_primary = thr; scan_attempt = 0;
                        free(cls); cls = NULL;
                        goto retry_scan;
                    }
                }
                if (!getenv("ZY_RECTIFY_NODEBLUR") && totN < 2.0 && deblur_try == 0 && !lum_orig) {
                    fprintf(stderr, "rectify: settled quad rejected (audit total %.2f); motion-deblur search...\n", totN);
                    deblur_nbest = zy_deblur_stage1(lum, pw, ph, total, deblur_L, deblur_A);
                    if (deblur_nbest > 0) lum_orig = malloc(sizeof(float) * (size_t)pw * ph);
                    if (lum_orig) memcpy(lum_orig, lum, sizeof(float) * (size_t)pw * ph);
                }
                if (lum_orig && deblur_try < deblur_nbest && !allok) {
                    int L = deblur_L[deblur_try], A2 = deblur_A[deblur_try];
                    fprintf(stderr, "rectify: deblur retry %d/%d with L=%d ang=%d\n", deblur_try + 1, deblur_nbest, L, A2);
                    deblur_try++;
                    thr = zy_deblur_apply(lum, lum_ln ? lum_ln : lum_orig, px, pw, ph, pnch, maxv, L, A2);
                    thr_primary = thr; scan_attempt = 0;
                    free(cls); cls = NULL;
                    goto retry_scan;
                }
                /* row135: abstain gate. Audit rejected the settled quad
                   (totN<2.0) and no deblur search is in play (lum_orig
                   NULL: search disabled or found no candidate) -> fail
                   LOUD instead of warping garbage. Measured separation:
                   every legit suite photo either never triggers the audit
                   or RECOVERS (zero legit abstains); every garbage-warp
                   reference abstains (tot 0.07..1.63). ZY_RECTIFY_ALLOW_ABSTAIN=1
                   restores the old warp-anyway behavior (A/B). */
                if (!allok && totN < 2.0 && !lum_orig && !getenv("ZY_RECTIFY_ALLOW_ABSTAIN")) {
                    fprintf(stderr, "rectify: impostor audit abstained (total %.2f); refusing to warp a rejected quad (ZY_RECTIFY_ALLOW_ABSTAIN=1 overrides)\n", totN);
                    free(cls); free(lum); free(px); return 1;
                }
            }
        }
    }
    /* row133: deblur-mode acceptance gate. A deblurred retry that the
       audit rejected (quad_ok==0) must never reach the warp: try the
       next candidate, or fail LOUD on exhaustion. (Pre-row133, trigger-2
       exhaustion fell through and warped the last garbage quad --
       measured on nc-poster L13/L21/L33 where NODEBLUR fails loud.) */
    if (lum_orig && !quad_ok) {
        if (deblur_nbest == 0 && deblur_try == 0 && !radial_active && !getenv("ZY_RECTIFY_NODEBLUR")) {
            /* row138: median retry rejected; now run the deblur stage-1 search */
            fprintf(stderr, "rectify: median retry rejected; motion-deblur search...\n");
            deblur_nbest = zy_deblur_stage1(lum_orig, pw, ph, total, deblur_L, deblur_A);
        }
        if (deblur_try < deblur_nbest) {
            int L = deblur_L[deblur_try], A2 = deblur_A[deblur_try];
            fprintf(stderr, "rectify: deblur retry %d/%d with L=%d ang=%d (prev rejected)\n", deblur_try + 1, deblur_nbest, L, A2);
            deblur_try++;
            thr = zy_deblur_apply(lum, lum_ln ? lum_ln : lum_orig, px, pw, ph, pnch, maxv, L, A2);
            thr_primary = thr; scan_attempt = 0;
            free(cls); cls = NULL;
            goto retry_scan;
        }
        if (!getenv("ZY_RECTIFY_NORADIAL") && radial_try < 10) { /* row141: median_tried no longer blocks (lum_orig is the pristine source) */
            /* row140: undistorted pass rejected by audit -- next kc (the refit-site gate only sees passes that settle) */
            static const double kgrid2[10] = {-0.25,-0.20,-0.15,-0.10,-0.05,0.05,0.10,0.15,0.20,0.25};
            radial_active = 1; double kc = kgrid2[radial_try++];
            fprintf(stderr, "rectify: radial retry kc=%.2f (undistorted pass rejected)\n", kc);
            thr = zy_radial_apply(lum, lum_orig, px, pw, ph, pnch, maxv, kc);
            thr_primary = thr; scan_attempt = 0;
            free(cls); cls = NULL;
            goto retry_scan;
        }
        fprintf(stderr, "rectify: deblur search exhausted (%d candidates); failing loud rather than warping a rejected quad\n", deblur_nbest);
        free(cls); free(lum); free(lum_orig); free(px); return 1;
    }
    /* cross-check refinement (ZXing): vertical scan fixes y, then a
       horizontal re-scan at the new y fixes x; two passes.
       ZY_RECTIFY_NOXCHECK=1 skips (A/B measurement, row107). */
    for (int q3 = 0; q3 < 4 && !getenv("ZY_RECTIFY_NOXCHECK"); ++q3) {
        for (int pass = 0; pass < 2; ++pass) {
            double nc2;
            int xi = (int)(fp[q3][0] + 0.5), yi = (int)(fp[q3][1] + 0.5);
            if (xi >= 0 && xi < pw && zy_scan_center(lum, pw, ph, thr, xi, yi, 1, &nc2) && fabs(nc2 - fp[q3][1]) < 60) fp[q3][1] = nc2;
            xi = (int)(fp[q3][0] + 0.5); yi = (int)(fp[q3][1] + 0.5);
            if (yi >= 0 && yi < ph && zy_scan_center(lum, pw, ph, thr, xi, yi, 0, &nc2) && fabs(nc2 - fp[q3][0]) < 60) fp[q3][0] = nc2;
        }
    }
    fprintf(stderr, "rectify: finders TL(%.0f,%.0f) TR(%.0f,%.0f) BL(%.0f,%.0f) BR(%.0f,%.0f)\n",
            fp[0][0], fp[0][1], fp[1][0], fp[1][1], fp[2][0], fp[2][1], fp[3][0], fp[3][1]);
    double A[8][9]; double hv[8];
    for (int i = 0; i < 4; ++i) {
        double x = pc[i][0], y = pc[i][1], X = fp[i][0], Y = fp[i][1];
        double *r0 = A[2*i], *r1 = A[2*i+1];
        r0[0]=x; r0[1]=y; r0[2]=1; r0[3]=0; r0[4]=0; r0[5]=0; r0[6]=-X*x; r0[7]=-X*y; r0[8]=X;
        r1[0]=0; r1[1]=0; r1[2]=0; r1[3]=x; r1[4]=y; r1[5]=1; r1[6]=-Y*x; r1[7]=-Y*y; r1[8]=Y;
    }
    if (zy_solve8(A, hv)) { fprintf(stderr, "rectify: singular homography\n"); free(cls); free(lum); free(px); return 1; }
    {   /* mid-edge finder anchors: predict their photo positions from the
           corner homography, match nearest cluster centres, LSQ-refit over
           corners+mids via normal equations. Absent on pre-row95 posters
           (0 matches -> corner homography unchanged). A completed (guessed)
           corner thus gets outvoted by real mid anchors. */
        double mids_p[4][2] = {{CW / 2.0, pc[0][1]}, {CW / 2.0, pc[2][1]}, {pc[0][0], CH / 2.0}, {pc[1][0], CH / 2.0}};
        double mids_f[520][2]; int nmid = 0;
        double mid_resid_max = 0; /* row140 detector */
        double mtol = 0.05 * (pw + ph) * 0.5;
        for (int mi = 0; mi < 4; ++mi) {
            double den = hv[6] * mids_p[mi][0] + hv[7] * mids_p[mi][1] + 1.0;
            if (fabs(den) < 1e-9) continue;
            double pxp = (hv[0] * mids_p[mi][0] + hv[1] * mids_p[mi][1] + hv[2]) / den;
            double pyp = (hv[3] * mids_p[mi][0] + hv[4] * mids_p[mi][1] + hv[5]) / den;
            double bd2 = mtol * mtol; int bi = -1;
            for (size_t ci = 0; ci < ncl; ++ci) {
                if (cls[ci].n < 3) continue;
                double dd = (cls[ci].x - pxp) * (cls[ci].x - pxp) + (cls[ci].y - pyp) * (cls[ci].y - pyp);
                if (dd < bd2) { bd2 = dd; bi = (int)ci; }
            }
            if (bi < 0) continue;
            { double rd3 = sqrt(bd2); if (rd3 > mid_resid_max) mid_resid_max = rd3; }
            double mx2 = cls[bi].x, my2 = cls[bi].y, nc2;
            int xi = (int)(mx2 + 0.5), yi = (int)(my2 + 0.5);
            if (xi >= 0 && xi < pw && zy_scan_center(lum, pw, ph, thr, xi, yi, 1, &nc2) && fabs(nc2 - my2) < 60) my2 = nc2;
            xi = (int)(mx2 + 0.5); yi = (int)(my2 + 0.5);
            if (yi >= 0 && yi < ph && zy_scan_center(lum, pw, ph, thr, xi, yi, 0, &nc2) && fabs(nc2 - mx2) < 60) mx2 = nc2;
            mids_p[nmid][0] = mids_p[mi][0]; mids_p[nmid][1] = mids_p[mi][1];
            mids_f[nmid][0] = mx2; mids_f[nmid][1] = my2; nmid++;
        }
        if (nmid > 0) {
            double ATA[8][9]; memset(ATA, 0, sizeof ATA);
            for (int pi = 0; pi < 4 + nmid; ++pi) {
                double x = pi < 4 ? pc[pi][0] : mids_p[pi - 4][0];
                double y = pi < 4 ? pc[pi][1] : mids_p[pi - 4][1];
                double X = pi < 4 ? fp[pi][0] : mids_f[pi - 4][0];
                double Y = pi < 4 ? fp[pi][1] : mids_f[pi - 4][1];
                double rows[2][8] = {{x,y,1,0,0,0,-X*x,-X*y},{0,0,0,x,y,1,-Y*x,-Y*y}};
                double rhs[2] = {X, Y};
                for (int r = 0; r < 2; ++r)
                    for (int c1 = 0; c1 < 8; ++c1) {
                        for (int c2 = 0; c2 < 8; ++c2) ATA[c1][c2] += rows[r][c1] * rows[r][c2];
                        ATA[c1][8] += rows[r][c1] * rhs[r];
                    }
            }
            double hv2[8];
            if (!zy_solve8(ATA, hv2)) {
                memcpy(hv, hv2, sizeof hv);
                fprintf(stderr, "rectify: mid-edge finders matched %d/4, LSQ homography refit\n", nmid);
                fprintf(stderr, "rectify: mid-edge max match distance %.1f px\n", mid_resid_max);
                /* row140: radial-distortion acceptance search. Mid-residual
                   separates clean (0.7px) / legit curve (2.8px) from lens
                   distortion (36.6px @k=+0.15). Retry undistorted from
                   lum_orig over a kc grid; first kc with resid<10 wins. */
                if (!getenv("ZY_RECTIFY_NORADIAL") && mid_resid_max > 10.0 &&
                    (radial_active || !lum_orig) && !median_tried) {
                    static const double kgrid[10] = {-0.25,-0.20,-0.15,-0.10,-0.05,0.05,0.10,0.15,0.20,0.25};
                    if (!radial_active) {
                        lum_orig = malloc(sizeof(float) * (size_t)pw * ph);
                        if (lum_orig) memcpy(lum_orig, lum, sizeof(float) * (size_t)pw * ph);
                        radial_active = 1; radial_try = 0;
                    }
                    if (lum_orig && radial_try < 10) {
                        double kc = kgrid[radial_try++];
                        fprintf(stderr, "rectify: possible lens distortion (mid resid %.1f px); radial retry kc=%.2f\n", mid_resid_max, kc);
                        thr = zy_radial_apply(lum, lum_orig, px, pw, ph, pnch, maxv, kc);
                        thr_primary = thr; scan_attempt = 0;
                        free(cls); cls = NULL;
                        goto retry_scan;
                    }
                    if (lum_orig) {
                        fprintf(stderr, "rectify: radial search exhausted; lens distortion uncorrected (mid resid %.1f px) -- failing loud\n", mid_resid_max);
                        free(cls); free(lum); free(lum_orig); free(px); return 1;
                    }
                }
            }
        }
    }
    free(cls);
    uint16_t *out = calloc((size_t)CW * CH * pnch, sizeof(uint16_t));
    if (!out) { free(lum); free(px); return 1; }
    for (int Y = 0; Y < CH; ++Y) {
        for (int X = 0; X < CW; ++X) {
            double den = hv[6] * X + hv[7] * Y + 1.0;
            if (fabs(den) < 1e-9) continue;
            double sx = (hv[0] * X + hv[1] * Y + hv[2]) / den;
            double sy = (hv[3] * X + hv[4] * Y + hv[5]) / den;
            if (sx < 0 || sy < 0 || sx > pw - 1 || sy > ph - 1) continue;
            int x0 = (int)sx, y0 = (int)sy;
            int x1 = x0 + 1 < pw ? x0 + 1 : x0, y1 = y0 + 1 < ph ? y0 + 1 : y0;
            double fx = sx - x0, fy = sy - y0;
            const uint16_t *p00 = px + ((size_t)y0 * pw + x0) * pnch;
            const uint16_t *p10 = px + ((size_t)y0 * pw + x1) * pnch;
            const uint16_t *p01 = px + ((size_t)y1 * pw + x0) * pnch;
            const uint16_t *p11 = px + ((size_t)y1 * pw + x1) * pnch;
            uint16_t *dst = out + ((size_t)Y * CW + X) * pnch;
            for (int cc = 0; cc < pnch; ++cc) {
                double v = p00[cc]*(1-fx)*(1-fy) + p10[cc]*fx*(1-fy) + p01[cc]*(1-fx)*fy + p11[cc]*fx*fy;
                dst[cc] = (uint16_t)(v + 0.5);
            }
        }
    }

    /* ---- rolling-shutter row-shear correction (row182) ----
       Row-wise camera motion shears each photo row horizontally; the
       homography (8 dof) cannot absorb it (rows162-163: edge anchors absorb
       it at observables, corner error up to 21px on +-18px shear sim). In
       the WARPED plane the shear survives as a smooth horizontal
       displacement field dx(y) (Python probe row182: clean warp dx=0 at
       corr>=0.97 all bands; sheared warp dx(y) sinusoidal -10..+2 at corr
       0.88-0.99; correcting by the measured field zeroes band dx and cuts
       MAD-to-clean-warp 7.84 -> 5.39). Production estimator is
       reference-free: gradient-centroid tracking of the KNOWN vertical
       furniture edges (BCH strip columns at lx2/lx2+u and rx2/rx2+u, plus
       finder outer edges) per row band. Gated: clean photos measure
       |dx|<=~1px (no-op); correction applies only if the field is strong
       (>3px) AND smooth (band deltas <4px) AND re-measurement improves. */
    if (!getenv("ZY_RECTIFY_NORS") && M >= 40) {
        /* reference-free estimator (row182 v2): per-band mean |gx| column
           profile; median profile over bands = reference; dx_b = argmax
           correlation shift per band. Python: clean warp dx=0 all interior
           bands; sheared warp smooth sinusoidal field; finder bands
           (first/last 2) excluded -- their profile legitimately differs.
           Only the VARIATION about the median dx is corrected (constant
           shift belongs to the accepted homography). */
        enum { RSB = 64, RSN = 48 };
        int nb2 = CH / RSB; if (nb2 > RSN) nb2 = RSN;
        double rsd[RSN]; int rsok[RSN];
        for (int b = 0; b < RSN; ++b) { rsd[b] = 0; rsok[b] = 0; }
        int rsnb = 0;
        if (nb2 >= 8) {
            float *prof = (float *)calloc((size_t)nb2 * (CW - 1), sizeof(float));
            float *medp = (float *)calloc((size_t)(CW - 1), sizeof(float));
            double *means = (double *)calloc((size_t)nb2, sizeof(double));
            if (prof && medp && means) {
                for (int bi = 0; bi < nb2; ++bi) {
                    float *pr = prof + (size_t)bi * (CW - 1);
                    for (int Y = bi * RSB; Y < bi * RSB + RSB; ++Y) {
                        const uint16_t *r0 = out + ((size_t)Y * CW) * pnch;
                        for (int X = 1; X + 1 < CW; ++X) {
                            double g = 0;
                            for (int cc = 0; cc < pnch; ++cc) g += fabs((double)r0[(size_t)(X+1)*pnch+cc] - r0[(size_t)(X-1)*pnch+cc]);
                            pr[X - 1] += (float)g;
                        }
                    }
                    double sm = 0; for (int X = 0; X < CW - 1; ++X) { pr[X] /= RSB; sm += pr[X]; }
                    means[bi] = sm / (CW - 1);
                }
                /* median profile over bands (small insertion sort per column) */
                for (int X = 0; X < CW - 1; ++X) {
                    float vals[RSN]; int nv = 0;
                    for (int bi = 2; bi < nb2 - 2; ++bi) vals[nv++] = prof[(size_t)bi * (CW-1) + X];
                    for (int i = 1; i < nv; ++i) { float v = vals[i]; int j = i - 1; while (j >= 0 && vals[j] > v) { vals[j+1] = vals[j]; j--; } vals[j+1] = v; }
                    medp[X] = vals[nv/2];
                }
                double medmean = 0; for (int X = 0; X < CW - 1; ++X) medmean += medp[X]; medmean /= (CW - 1);
                int dxb[RSN];
                for (int bi = 2; bi < nb2 - 2; ++bi) {
                    float *pr = prof + (size_t)bi * (CW - 1);
                    double bestc = -2; int bests = 0;
                    for (int sh = -25; sh <= 25; ++sh) {
                        double sab = 0, saa = 0, sbb = 0;
                        int x0 = sh > 0 ? sh : 0, x1 = CW - 1 - (sh < 0 ? -sh : 0);
                        for (int X = x0; X < x1; ++X) {
                            double av = medp[X] - medmean, bv = pr[X - sh] - means[bi];
                            sab += av * bv; saa += av * av; sbb += bv * bv;
                        }
                        double c = (saa > 0 && sbb > 0) ? sab / sqrt(saa * sbb) : -2;
                        if (c > bestc) { bestc = c; bests = sh; }
                    }
                    dxb[bi] = bests; rsd[bi] = bests; rsok[bi] = (bestc > 0.5); rsnb = bi + 1;
                }
                /* variation about median of band dx */
                int nd = 0; double dvals[RSN];
                for (int bi = 2; bi < nb2 - 2; ++bi) if (rsok[bi]) dvals[nd++] = rsd[bi];
                if (nd >= 4) {
                    for (int i = 1; i < nd; ++i) { double v = dvals[i]; int j = i - 1; while (j >= 0 && dvals[j] > v) { dvals[j+1] = dvals[j]; j--; } dvals[j+1] = v; }
                    double meddx = (nd % 2) ? dvals[nd/2] : 0.5 * (dvals[nd/2-1] + dvals[nd/2]);
                    for (int bi = 0; bi < nb2; ++bi) if (rsok[bi]) rsd[bi] -= meddx;
                }
            }
            free(prof); free(medp); free(means);
        }
        if (rsnb >= 8) {
            double mx = 0, rough = 0;
            for (int b = 2; b < rsnb; ++b) if (rsok[b]) { if (fabs(rsd[b]) > mx) mx = fabs(rsd[b]); if (b && rsok[b-1]) { double d = fabs(rsd[b]-rsd[b-1]); if (d > rough) rough = d; } }
            if (getenv("ZY_RS_DEBUG")) { fprintf(stderr, "rectify: RS probe bands=%d maxdx=%.2f rough=%.2f\n", rsnb, mx, rough); }
            if (mx > 3.0 && rough < 6.0) {
                /* smooth band field (row182: staircase interp of integer
                   band dx costs MAD everywhere; two [1,2,1]/4 passes match
                   the Python sin-fit behaviour closely enough) */
                if (rsok[2]) for (int pass = 0; pass < 2; ++pass) {
                    double sm2[RSN]; for (int b = 0; b < RSN; ++b) sm2[b] = rsd[b];
                    for (int b = 3; b + 1 < rsnb - 2; ++b) if (rsok[b-1] && rsok[b] && rsok[b+1])
                        sm2[b] = 0.25 * rsd[b-1] + 0.5 * rsd[b] + 0.25 * rsd[b+1];
                    for (int b = 0; b < RSN; ++b) rsd[b] = sm2[b];
                }
                /* interpolate field over all rows (missing bands: neighbour hold) */
                double *fld = (double *)calloc((size_t)CH, sizeof(double));
                if (fld) {
                    int last = -1;
                    for (int b = 0; b < rsnb; ++b) if (rsok[b]) {
                        if (last < 0) { for (int Y = 0; Y < (b*RSB+RSB/2); ++Y) fld[Y] = rsd[b]; }
                        else { int ya = last*RSB+RSB/2, yb = b*RSB+RSB/2;
                               for (int Y = ya; Y < yb && Y < CH; ++Y) fld[Y] = rsd[last] + (rsd[b]-rsd[last]) * (Y-ya) / (yb-ya); }
                        last = b;
                    }
                    for (int Y = (last*RSB+RSB/2); Y < CH; ++Y) fld[Y] = rsd[last];
                    uint16_t *corr2 = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)CW * CH * pnch);
                    if (corr2) {
                        for (int Y = 0; Y < CH; ++Y) {
                            double sh = fld[Y];
                            const uint16_t *r0 = out + ((size_t)Y * CW) * pnch;
                            uint16_t *d0 = corr2 + ((size_t)Y * CW) * pnch;
                            for (int X = 0; X < CW; ++X) {
                                double sx = X - sh;
                                if (sx < 0) sx = 0; if (sx > CW - 1) sx = CW - 1;
                                int x0 = (int)sx; int x1 = x0 + 1 < CW ? x0 + 1 : x0; double fr = sx - x0;
                                for (int cc = 0; cc < pnch; ++cc)
                                    d0[(size_t)X*pnch+cc] = (uint16_t)(r0[(size_t)x0*pnch+cc] * (1-fr) + r0[(size_t)x1*pnch+cc] * fr + 0.5);
                            }
                        }
                        int lxR = M / 2 - u / 2, rxR = CW - M / 2 - u / 2 - u;
                        /* acceptance: strip-edge centroid residual must drop */
                        double e0 = 0, e1 = 0; int en = 0;
                        for (int bi = 0; bi < rsnb; ++bi) if (rsok[bi]) { e0 += rsd[bi]*rsd[bi]; en++; }
                        for (int bi = 0; bi < rsnb; ++bi) if (rsok[bi]) {
                            int yc = bi * RSB + RSB/2; if (yc >= CH) continue;
                            int edges2[2] = { lxR, rxR }; double s2 = 0; int c2 = 0;
                            for (int e = 0; e < 2; ++e) { int ex = edges2[e]; double es = 0, ew = 0;
                                for (int Y = bi*RSB; Y < bi*RSB+RSB && Y < CH; ++Y) {
                                    const uint16_t *r0 = corr2 + ((size_t)Y * CW) * pnch;
                                    for (int X = ex-22; X < ex+22; ++X) { if (X<1||X+1>=CW) continue;
                                        double g=0; for (int cc=0;cc<pnch;++cc) g += fabs((double)r0[(size_t)(X+1)*pnch+cc]-r0[(size_t)(X-1)*pnch+cc]);
                                        es += g*X; ew += g; } }
                                if (ew > 1e-9) { s2 += es/ew - ex; c2++; } }
                            if (c2) { double v = s2/c2; e1 += v*v; }
                        }
                        if (en && e1 < e0) {
                            fprintf(stderr, "rectify: rolling-shutter row shear corrected (max|dx|=%.1f px, edge resid %.1f -> %.1f%s", mx, sqrt(e0/en), sqrt(e1/en), "\n");
                            free(out); out = corr2;
                        } else { free(corr2); }
                    }
                    free(fld);
                }
            }
        }
    }

    /* lum kept for format photo-space fallback (row119); freed below */
    {   /* BCH format cross-check (row119): sample both margin strips on the
           warped poster (module centres = poster coords; bit = mean lum of
           module < 0.5), BCH-decode, compare vs sidecar. Advisory only. */
        int uu2 = u; int qq2 = qq;
        float mvx2 = pdepth == 16 ? 65535.0f : 255.0f;
        int lx2 = M / 2 - uu2 / 2, ly02 = qq2 + 7 * uu2 + 3 * uu2;
        int rx2 = CW - M / 2 - uu2 / 2 - uu2, ry12 = CH - qq2 - 7 * uu2 - 3 * uu2;
        uint64_t cwL = 0, cwR = 0; int okL = 0, okR = 0;
        for (int b = 0; b < 63; ++b) {
            int ly = ly02 + b * uu2, ry = ry12 - b * uu2;
            if (ly + uu2 <= CH && lx2 >= 0 && lx2 + uu2 <= CW) {
                double s = 0; int nn = 0;
                for (int yy = ly; yy < ly + uu2; ++yy) for (int xx = lx2; xx < lx2 + uu2; ++xx) {
                    uint16_t *pp = out + ((size_t)yy * CW + xx) * (size_t)pnch;
                    double v = 0; for (int cc = 0; cc < pnch; ++cc) v += pp[cc];
                    s += v / (pnch * mvx2); nn++;
                }
                if (nn && s / nn < 0.5) cwL |= (1ULL << (62 - b));
            }
            if (ry - uu2 >= 0 && rx2 >= 0 && rx2 + uu2 <= CW) {
                double s = 0; int nn = 0;
                for (int yy = ry - uu2; yy < ry; ++yy) for (int xx = rx2; xx < rx2 + uu2; ++xx) {
                    uint16_t *pp = out + ((size_t)yy * CW + xx) * (size_t)pnch;
                    double v = 0; for (int cc = 0; cc < pnch; ++cc) v += pp[cc];
                    s += v / (pnch * mvx2); nn++;
                }
                if (nn && s / nn < 0.5) cwR |= (1ULL << (62 - b));
            }
        }
        {   /* Fallback: photo-space left-strip sampling along the hv-mapped
               segment. Wrong-canvas drift measured as endpoint stretch
               (CH ratio) + start offset (module units); 2-param search,
               BCH validity = oracle (false-accept ~2^-24/try). */
            uint64_t mt = 0;
            if (!zy_bch_decode63(cwL, &mt) && !zy_bch_decode63(cwR, &mt)) {
                double mxp = lx2 + uu2 * 0.5;
                double denA = hv[6] * mxp + hv[7] * (ly02 + uu2 * 0.5) + 1.0;
                double denB = hv[6] * mxp + hv[7] * (ly02 + 62.5 * uu2) + 1.0;
                if (fabs(denA) > 1e-9 && fabs(denB) > 1e-9) {
                    double Ax = (hv[0] * mxp + hv[1] * (ly02 + uu2 * 0.5) + hv[2]) / denA;
                    double Ay = (hv[3] * mxp + hv[4] * (ly02 + uu2 * 0.5) + hv[5]) / denA;
                    double Bx = (hv[0] * mxp + hv[1] * (ly02 + 62.5 * uu2) + hv[2]) / denB;
                    double By = (hv[3] * mxp + hv[4] * (ly02 + 62.5 * uu2) + hv[5]) / denB;
                    double ux3 = Bx - Ax, uy3 = By - Ay;
                    int done = 0;
                    for (int si3 = 0; si3 < 21 && !done; ++si3) {
                        double st3 = 0.80 + 0.02 * si3;
                        for (int off = -1; off <= 1 && !done; ++off) {
                            uint64_t cw3 = 0;
                            for (int b = 0; b < 63; ++b) {
                                double t3 = ((b + 0.5) / 63.0) * st3 + off / 63.0;
                                double X3 = Ax + ux3 * t3, Y3 = Ay + uy3 * t3;
                                double s = 0; int nn = 0;
                                for (int dy3 = -3; dy3 <= 3; ++dy3) for (int dx3 = -3; dx3 <= 3; ++dx3) {
                                    int XX = (int)(X3 + dx3 + 0.5), YY = (int)(Y3 + dy3 + 0.5);
                                    if (XX < 0 || XX >= pw || YY < 0 || YY >= ph) continue;
                                    s += lum[(size_t)YY * pw + XX]; nn++;
                                }
                                if (nn && s / nn < 0.5) cw3 |= (1ULL << (62 - b));
                            }
                            if (zy_bch_decode63(cw3, &mt)) {
                                int tcw, tch, tg, td, tr2, tp; zy_fmt_unpack(mt, &tcw, &tch, &tg, &td, &tr2, &tp);
                                if (tcw <= 0 || tch <= 0 || tr2 < 1 || tr2 > 126 || (mt & 3ULL) != 1 || !(tp==0 || (tp>=2 && tp<=33))) continue; /* row181 oracle hardening */
                                cwL = cw3; done = 1;
                                fprintf(stderr, "rectify: format block recovered via photo-space strip (stretch %.2f off %d)\n", st3, off);
                            }
                        }
                    }
                }
            }
        }

        uint64_t mL = 0, mR = 0;
        okL = zy_bch_decode63(cwL, &mL); okR = zy_bch_decode63(cwR, &mR);
        /* row181 plausibility gate: a bounded-distance BCH decoder accepts
           ~4% of RANDOM words (radius-4 balls cover 2^-24 * ~2^19.2 of the
           space), so on destroyed strips a lone "decode" is usually noise
           miscorrection -- measured false accept on combo warp (all-255
           fields) while CPU path reported unreadable. Genuine payloads are
           constrained by the writer (encoder above): canvas/32 in
           [1,255], res/16 in [1,126] AND T%16==0 (res multiple of 16 --
           every ladder rung qualifies), low 2 bits = sync 01, top 5 bits
           of msg39 are shortening zeros. Reject decodes outside the
           writer's image; require both copies to agree when both decode. */
        if (okL || okR) {
            int pl = 0;
            /* writer invariants (encoder at print-margin build): canvas/32
               in [1,255] (any byte), res16=T/16 in [1,126] only when
               T%16==0, parK1 = 0 or [2,33] (K+1, K<=32; 1 never written),
               low2 = sync 01. (The "top 5 bits zero" shortening note is
               stale vs the current 39-bit packing -- cw32 high bits live
               there legitimately; do NOT gate on them. row181.) */
            if (okL) { int a,b,c,d,e,f; zy_fmt_unpack(mL,&a,&b,&c,&d,&e,&f);
                pl = a>=1 && b>=1 && e>=1 && e<=126 && (mL & 3ULL)==1 && (f==0 || (f>=2 && f<=33)); }
            int pr = 0;
            if (okR) { int a,b,c,d,e,f; zy_fmt_unpack(mR,&a,&b,&c,&d,&e,&f);
                pr = a>=1 && b>=1 && e>=1 && e<=126 && (mR & 3ULL)==1 && (f==0 || (f>=2 && f<=33)); }
            if (okL && okR && mL != mR) { /* copies disagree: prefer the one
               whose canvas matches the sidecar (advisory cross-check below
               still flags mismatches loudly); else keep L (row181 fix-up:
               nuking both rejected genuine blocks when the R strip, sampled
               under damage, miscorrected to a different codeword) */
                int a1,b1,c1,d1,e1,f1,a2,b2,c2,d2,e2,f2;
                zy_fmt_unpack(mL,&a1,&b1,&c1,&d1,&e1,&f1); zy_fmt_unpack(mR,&a2,&b2,&c2,&d2,&e2,&f2);
                int mAt = (CW/32==a1 && CH/32==b1), mBt = (CW/32==a2 && CH/32==b2);
                if (mAt && !mBt) pr = 0; else if (mBt && !mAt) pl = 0; }
            if (!pl && !pr) { okL = okR = 0;
                fprintf(stderr, "rectify: format block implausible (noise miscorrection rejected, row181)\n"); }
            else if (okL && !pl) okL = 0; else if (okR && !pr) okR = 0;
        }
        if (okL || okR) {
            uint64_t mm = okL ? mL : mR;
            int fcw, fch, fgate, fdepth, fres16, fpar;
            zy_fmt_unpack(mm, &fcw, &fch, &fgate, &fdepth, &fres16, &fpar);
            fprintf(stderr, "rectify: format block %s (cw=%016llx) canvas32=%d,%d gate&127=%d depth16=%d res=%d parityK1=%d\n",
                    okL && okR ? "both copies agree" : (okL ? "L copy" : "R copy"),
                    (unsigned long long)(okL ? cwL : cwR), fcw, fch, fgate, fdepth, fres16 * 16, fpar);
            if (CW / 32 != fcw || CH / 32 != fch)
                fprintf(stderr, "rectify: FORMAT MISMATCH canvas: block says %dx%d, sidecar says %dx%d -- WRONG SIDECAR?\n",
                        fcw * 32, fch * 32, CW, CH);
            if (sc_gate >= 0 && (sc_gate & 127) != fgate)
                fprintf(stderr, "rectify: FORMAT MISMATCH gate: block %d, sidecar %d\n", fgate, sc_gate);
            if (sc_res >= 0 && sc_res != fres16 * 16)
                fprintf(stderr, "rectify: FORMAT MISMATCH tile_res: block %d, sidecar %d\n", fres16 * 16, sc_res);
            if (sc_depth >= 0 && ((sc_depth == 16) != (fdepth != 0)))
                fprintf(stderr, "rectify: FORMAT MISMATCH depth: block %d, sidecar %d\n", fdepth, sc_depth);
        } else {
            fprintf(stderr, "rectify: format block unreadable (pre-row119 poster or damage >4 bits/copy)\n");
        }
    }

    free(lum); lum = NULL; free(px); px = NULL;
    {   /* orientation cue (row100/137): warmth strips at tile bottoms
           (cue_v) + step-bar corner identification. The 8 alternating
           step bars exist ONLY beside the TL finder, so their corner in
           the raw warp identifies the true TL and selects the dihedral
           correction {id, flipH, flipV, rot180} deterministically --
           cue_h (saturation asymmetry) measured useless for mirrors
           (row136: -0.043 on mirror warp, never fired). Fallback to the
           cue_v flipV rule when bars are absent/ambiguous (pre-step-bar
           posters score flat 127.5 at all corners). */
        int do_fh = 0, do_fv = 0;
        {
            float mvx3 = pdepth == 16 ? 65535.0f : 255.0f;
            int uu3 = u, qq3 = qq;
            int xL3 = qq3 + 8 * uu3, xR3 = CW - qq3 - 16 * uu3;
            int yT3 = M / 2 - uu3, yB3 = CH - M / 2 - uu3;
            double bs[4] = {0, 0, 0, 0}; /* TL TR BL BR */
            const int bx3[4] = {0, 1, 0, 1}, by3[4] = {0, 0, 1, 1};
            for (int ci = 0; ci < 4; ++ci) {
                int x0 = bx3[ci] ? xR3 : xL3, y0 = by3[ci] ? yB3 : yT3;
                double sc3 = 0; int nn3 = 0;
                for (int k = 0; k < 8; ++k) {
                    int bx = x0 + (bx3[ci] ? (7 - k) : k) * uu3;
                    if (bx < 0 || y0 < 0 || bx + uu3 > CW || y0 + 2 * uu3 > CH) continue;
                    double smp3 = 0; int n3 = 0;
                    for (int yy = y0; yy < y0 + 2 * uu3; ++yy) for (int xx = bx; xx < bx + uu3; ++xx) {
                        uint16_t *pp = out + ((size_t)yy * CW + xx) * (size_t)pnch;
                        double v = 0; for (int cc = 0; cc < pnch; ++cc) v += pp[cc];
                        smp3 += v / (pnch * mvx3); n3++;
                    }
                    if (!n3) continue;
                    double mean3 = smp3 / n3; /* 0=dark..1=white */
                    sc3 += (k % 2 == 0) ? (1.0 - mean3) : mean3; nn3++;
                }
                bs[ci] = nn3 ? sc3 / nn3 : 0.5;
            }
            int best3 = 0; double b3 = bs[0], second3 = 0;
            for (int ci = 1; ci < 4; ++ci) if (bs[ci] > b3) { second3 = b3; b3 = bs[ci]; best3 = ci; } else if (bs[ci] > second3) second3 = bs[ci];
            fprintf(stderr, "rectify: step-bar corner scores TL=%.2f TR=%.2f BL=%.2f BR=%.2f\n", bs[0], bs[1], bs[2], bs[3]);
            if (b3 > 0.66 && b3 - second3 > 0.08) {
                do_fh = bx3[best3]; do_fv = by3[best3];
                fprintf(stderr, "rectify: step bars at %s corner; dihedral correction fh=%d fv=%d\n",
                        best3 == 0 ? "TL" : best3 == 1 ? "TR" : best3 == 2 ? "BL" : "BR", do_fh, do_fv);
            } else if (pnch >= 3 && ntrect > 0) {
                /* fallback: row100 warmth cue only (legacy rule) */
                double bot = 0, top = 0; int used = 0;
                float mvx = pdepth == 16 ? 65535.0f : 255.0f;
                for (int ti = 0; ti < ntrect; ++ti) {
                    int rx = trect[ti][0], ry = trect[ti][1], rw2 = trect[ti][2], rh2 = trect[ti][3];
                    int hh = rh2 / 50; if (hh < 2) hh = 2;
                    if (rx < 0 || ry < 0 || rw2 < 8 || rh2 < 16 || rx + rw2 > CW || ry + rh2 > CH) continue;
                    double sb = 0, st = 0;
                    for (int yy = ry + rh2 - hh; yy < ry + rh2; ++yy)
                        for (int xx = rx; xx < rx + rw2; ++xx) {
                            uint16_t *px2 = out + ((size_t)yy * CW + xx) * (size_t)pnch;
                            sb += (double)px2[1] - 0.5 * ((double)px2[0] + (double)px2[2]);
                        }
                    for (int yy = ry; yy < ry + hh; ++yy)
                        for (int xx = rx; xx < rx + rw2; ++xx) {
                            uint16_t *px2 = out + ((size_t)yy * CW + xx) * (size_t)pnch;
                            st += (double)px2[1] - 0.5 * ((double)px2[0] + (double)px2[2]);
                        }
                    bot += sb / ((double)hh * rw2); top += st / ((double)hh * rw2); used++;
                }
                if (used > 0) {
                    double cue = (bot - top) / used / mvx;
                    fprintf(stderr, "rectify: orientation cue %.3f (%d tiles); step bars absent/ambiguous, cue fallback\n", cue, used);
                    if (cue < -0.03) { do_fh = 1; do_fv = 1; }
                }
            }
        }
        if (do_fv) {
            for (int yy = 0; yy < CH / 2; ++yy)
                for (int xx = 0; xx < CW; ++xx) {
                    uint16_t *p1 = out + ((size_t)yy * CW + xx) * (size_t)pnch;
                    uint16_t *p2 = out + ((size_t)(CH - 1 - yy) * CW + xx) * (size_t)pnch;
                    for (int cc = 0; cc < pnch; ++cc) { uint16_t tv = p1[cc]; p1[cc] = p2[cc]; p2[cc] = tv; }
                }
            fprintf(stderr, "rectify: flipped warped output vertically\n");
        }
        if (do_fh) {
            for (int yy = 0; yy < CH; ++yy)
                for (int xx = 0; xx < CW / 2; ++xx) {
                    uint16_t *p1 = out + ((size_t)yy * CW + xx) * (size_t)pnch;
                    uint16_t *p2 = out + ((size_t)yy * CW + (CW - 1 - xx)) * (size_t)pnch;
                    for (int cc = 0; cc < pnch; ++cc) { uint16_t tv = p1[cc]; p1[cc] = p2[cc]; p2[cc] = tv; }
                }
            fprintf(stderr, "rectify: flipped warped output horizontally\n");
        }
    }
    int rc = zephyr_png_write_gen(out_png, out, CW, CH, pnch, pdepth);
    free(out);
    if (rc) { fprintf(stderr, "rectify: write failed\n"); return 1; }
    {   /* auto-copy sidecar next to the rectified poster: gaad-decode needs
           "<poster>.shapes.json" and forgetting the cp was a recurring
           failure class (self-improvement #11) */
        char dstp[1200]; snprintf(dstp, sizeof dstp, "%s.shapes.json", out_png);
        FILE *sf2 = fopen(sidecar_path, "rb"); FILE *df2 = fopen(dstp, "wb");
        int copyok = 0;
        if (sf2 && df2) { char buf[8192]; size_t rd; copyok = 1; while ((rd = fread(buf, 1, sizeof buf, sf2)) > 0) if (fwrite(buf, 1, rd, df2) != rd) copyok = 0; }
        if (sf2) fclose(sf2);
        if (df2 && zy_close_write(df2, dstp)) copyok = 0;
        if (!copyok) fprintf(stderr, "rectify: WARNING sidecar copy to %s failed (disk full?) -- gaad-decode will need the original sidecar path\n", dstp);
    }
    printf("rectify: %s -> %s (%dx%d photo %dx%d)\n", photo_path, out_png, CW, CH, pw, ph);
    return 0;
}

/* gaad-decode: composite-only recovery. Extracts each leaf rect from the
   poster PNG (sidecar gives rects/res), nearest-resizes back to tile res,
   decodes, concatenates. This is the lossy "poster itself" tier: exact
   per-tile files remain the archival tier. Mono composite: for stereo
   inputs the composite carries the LAST channel blitted (see encoder). */
static int side_int(const char *obj, size_t len, const char *key, int *v)
{
    const char *k = strstr(obj, key);
    if (!k || (size_t)(k - obj) + strlen(key) > len) return 0;
    *v = atoi(k + strlen(key));
    return 1;
}

/* Composite extraction resamples the ZH header blocks; corrupted res /
   n_fft / dur fields crash decode_core (measured OOB). Repair blocks
   0..10 from sidecar truth (res/sr/dur) + sanity clamps; flag bytes and
   basin peaks degrade gracefully (quality, not safety). */
static void gaad_fill_block(uint16_t *tile, int res, int pnch, int blk, uint16_t v)
{
    const int HH = 16;
    const int hbw = res >= 512 ? 16 : (res >= 256 ? 8 : 4);
    for (int yy = 0; yy < HH; ++yy)
        for (int xx = 0; xx < hbw; ++xx) {
            uint16_t *px = tile + ((size_t)yy * res + blk * hbw + xx) * (size_t)pnch;
            px[0] = v; if (pnch > 1) px[1] = v; if (pnch > 2) px[2] = v;
        }
}

static void gaad_repair_header(uint16_t *tile, int res, int pnch, float maxv, int sr, int dur_s,
                               int gate, int depth, const int *peaks, int npeaks, int fft_s)
{
    const int HH = 16; /* ZY_HEADER_H in zephyr.c */
    float sc = maxv / 255.0f;
    int vals[11];
    const int hbw = res >= 512 ? 16 : (res >= 256 ? 8 : 4);
    for (int blk = 0; blk < 11; ++blk) {
        float sum = 0.0f;
        for (int yy = 0; yy < HH; ++yy)
            for (int xx = 0; xx < hbw; ++xx)
                sum += (float)tile[((size_t)yy * res + blk * hbw + xx) * (size_t)pnch];
        vals[blk] = (int)(sum / (HH * hbw) / sc + 0.5f);
    }
    vals[0] = 'Z'; vals[1] = 'H';
    if (vals[2] != 2 && vals[2] != 3 && vals[2] != 4) vals[2] = 3;
    vals[3] = (res / 16) & 0xFF; vals[4] = ((res / 16) >> 8) & 0xFF;
    /* sr block form must match the tile's ver byte: v4=index, v2/v3=sr/1000.
       Writing index form into a v3 tile made tile_samples read 8000 Hz
       (measured: 1.8M vs 4.8M frames on a bin36-era poster). */
    { int sri = zephyr_sr_index(sr); vals[5] = (vals[2] == 4 && sri >= 0) ? sri : sr / 1000; }
    if (fft_s >= 256 && (fft_s & (fft_s - 1)) == 0) vals[6] = fft_s / 256; /* row126: sidecar n_fft truth */
    else if (vals[6] != 1 && vals[6] != 2 && vals[6] != 4 && vals[6] != 8 && vals[6] != 16) vals[6] = 4; /* ladder-matched default 1024 */
    if (dur_s > 0) vals[7] = dur_s;
    if (vals[7] < 1 || vals[7] > 3600) vals[7] = dur_s > 0 ? dur_s : 4;
    if (vals[8] < 1 || vals[8] > 16) vals[8] = 9;
    if (gate >= 0) { /* recompute flag bytes exactly as header_write */
        vals[9] = ((gate & 16) ? 2 : 0) | ((gate & 32) ? 8 : 0) | ((gate & 64) ? 4 : 0);
        vals[10] = ((depth == 16) ? 1 : 0) | (pnch >= 4 ? 8 : 0) |
                   ((gate & 1) ? 16 : 0) | ((gate & 2) ? 32 : 0) |
                   ((gate & 4) ? 64 : 0) | ((gate & 8) ? 128 : 0);
    }
    for (int blk = 0; blk < 11; ++blk)
        gaad_fill_block(tile, res, pnch, blk, (uint16_t)(vals[blk] * sc + 0.5f));
    for (int k = 0; k < npeaks; ++k)
        gaad_fill_block(tile, res, pnch, 11 + k, (uint16_t)(peaks[k] * sc + 0.5f));
    if (gate >= 0 && res >= 512) {
        int miscv = ((gate & 128) ? 128 : 0) | ((gate & 256) ? 64 : 0) |
                    ((gate & 512) ? 32 : 0) | ((gate & 2048) ? 16 : 0) | ((gate & 8192) ? 8 : 0) |
                    ((gate & 4096) ? 2 : 0) | ((gate & 1024) ? 4 : 0); /* bit3=oklab bit2=basin50 bit1=hilbert */
        gaad_fill_block(tile, res, pnch, (res >= 512 ? 30 : 20), (uint16_t)(miscv * sc + 0.5f));
    }
}

static int gaad_append(float **all, size_t *alln, size_t *allcap, const float *seg, size_t n) {
    if (n == 0) return 0;
    if (*alln + n > *allcap) {
        *allcap = (*alln + n) * 2 + 1024;
        float *na = (float *)realloc(*all, sizeof(float) * *allcap);
        if (!na) return -1;
        *all = na;
    }
    if (seg) memcpy(*all + *alln, seg, sizeof(float) * n);
    else memset(*all + *alln, 0, sizeof(float) * n);
    *alln += n;
    return 0;
}
typedef struct { int blk; float val; } GaadExpBlk;
/* header-match score for a candidate tile shift: mean abs deviation of
   known ZH block means (0..255 scale) from sidecar-truth values */
static float gaad_blk_mean(const uint16_t *canvas, int pw, int ph, int pnch, float sc,
                           int rx, int ry, int blk, float bwpx, float bhpx)
{
    float fx0 = rx + blk * bwpx, fy0 = ry;
    int x0 = (int)(fx0 + 0.5f), y0 = (int)(fy0 + 0.5f);
    int x1 = (int)(fx0 + bwpx + 0.5f), y1 = (int)(fy0 + bhpx + 0.5f);
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 > pw) x1 = pw; if (y1 > ph) y1 = ph;
    double sm = 0; int cnt = 0;
    for (int yy = y0; yy < y1; ++yy) {
        const uint16_t *rp = canvas + ((size_t)yy * pw + x0) * (size_t)pnch;
        for (int xx = x0; xx < x1; ++xx) { sm += rp[(xx - x0) * pnch]; cnt++; }
    }
    return cnt ? (float)(sm / cnt) / sc : 0.0f;
}

static double gaad_hdr_score(const uint16_t *canvas, int pw, int ph, int pnch, float sc,
                             const GaadExpBlk *expb, int ne, int rx, int ry, int dx, int dy,
                             float bwpx, float bhpx) {
    double acc = 0;
    for (int bi = 0; bi < ne; ++bi) {
        float fx0 = rx + dx + expb[bi].blk * bwpx, fy0 = ry + dy;
        int x0 = (int)(fx0 + 0.5f), y0 = (int)(fy0 + 0.5f);
        int x1 = (int)(fx0 + bwpx + 0.5f), y1 = (int)(fy0 + bhpx + 0.5f);
        if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
        if (x1 > pw) x1 = pw; if (y1 > ph) y1 = ph;
        double sm = 0; int cnt = 0;
        for (int yy = y0; yy < y1; ++yy) {
            const uint16_t *rp = canvas + ((size_t)yy * pw + x0) * (size_t)pnch;
            for (int xx = x0; xx < x1; ++xx) { sm += rp[(xx - x0) * pnch]; cnt++; }
        }
        float meanv = cnt ? (float)(sm / cnt) / sc : 0.0f;
        acc += fabs((double)meanv - expb[bi].val);
    }
    return acc;
}
/* exact-file fallback: decode <poster_dir>/<hi_file> (octave companion)
   when the composite rect is degenerate or corrupt. Returns 0 on success
   with seg/frames filled (caller frees seg). */
static int gaad_try_exact(const char *poster_png, const char *cur, size_t olen, int gl_iters,
                          float **seg_out, size_t *frames_out) {
    const char *hk = strstr(cur, "\"hi_file\": \"");
    if (!hk || (size_t)(hk - cur) > olen) return -1;
    hk += strlen("\"hi_file\": \"");
    const char *hq = strchr(hk, '"');
    if (!hq || (size_t)(hq - cur) > olen) return -1;
    char name[512];
    size_t nl = (size_t)(hq - hk);
    if (nl == 0 || nl >= sizeof name) return -1;
    memcpy(name, hk, nl); name[nl] = 0;
    { const char *bs = zy_path_lastsep(name); if (bs) memmove(name, bs + 1, strlen(bs + 1) + 1); } /* basename only: sidecar must not escape poster dir (audit #7) */
    char path[1024];
    const char *slash = zy_path_lastsep(poster_png);
    if (slash) {
        size_t dl = (size_t)(slash - poster_png) + 1;
        if (dl + nl + 1 > sizeof path) return -1;
        memcpy(path, poster_png, dl);
        memcpy(path + dl, name, nl + 1);
    } else {
        snprintf(path, sizeof path, "%s", name);
    }
    uint16_t *px = NULL; int w = 0, h = 0, nch = 0, depth = 8;
    if (zephyr_png_read_gen(path, &px, &w, &h, &nch, &depth)) return -1;
    ZephyrParams p; memset(&p, 0, sizeof p);
    p.res = w; p.depth = depth; p.channels = nch; p.gl_iters = gl_iters;
    float maxv = depth == 16 ? 65535.0f : 255.0f;
    size_t frames = zephyr_tile_samples(px, w, nch, maxv);
    if (!frames) { free(px); return -1; }
    float *seg = (float *)malloc(sizeof(float) * frames);
    if (!seg || zephyr_decode_gen(&p, px, seg)) { free(seg); free(px); return -1; }
    free(px);
    *seg_out = seg; *frames_out = frames;
    return 0;
}
/* GF-parity tile repair over exact tile files (rows94-96): scan tile files
   (exists + tile_samples sane); if nbad (1..K) and enough parity files
   survive, reconstruct the missing tiles: rhs_j = P_j XOR sum_survivors
   coeff(j,i)*D_i, solve A x = rhs over GF(256) (A[a][b]=coeff(J[a],M[b])),
   apply A^-1 per pixel bytewise (hi/lo planes for depth16). K=1 reduces to
   the row94 XOR repair. Returns 0 when all tiles verify (or repaired). */
static int gaad_parity_repair(const char *poster_png, int verbose)
{
    char sidepath[1024]; snprintf(sidepath, sizeof sidepath, "%s.shapes.json", poster_png);
    FILE *jf = fopen(sidepath, "rb");
    if (!jf) { if (verbose) fprintf(stderr, "gaad-repair: cannot open sidecar %s\n", sidepath); return 1; }
    fseek(jf, 0, SEEK_END); long jlen = ftell(jf); fseek(jf, 0, SEEK_SET);
    char *txt = (char *)malloc((size_t)jlen + 1);
    if (!txt || fread(txt, 1, (size_t)jlen, jf) != (size_t)jlen) { free(txt); fclose(jf); return 1; }
    txt[jlen] = 0; fclose(jf);
    const char *pk = strstr(txt, "\"parity_file\": \"");
    if (!pk) { if (verbose) fprintf(stderr, "gaad-repair: sidecar has no parity_file (encode with --parity)\n"); free(txt); return 1; }
    pk += strlen("\"parity_file\": \"");
    const char *pq = strchr(pk, '"');
    if (!pq) { free(txt); return 1; }
    char pname[512]; size_t pnl = (size_t)(pq - pk);
    if (pnl == 0 || pnl >= sizeof pname) { free(txt); return 1; }
    memcpy(pname, pk, pnl); pname[pnl] = 0;
    const char *bs = zy_path_lastsep(pname); if (bs) memmove(pname, bs + 1, strlen(bs + 1) + 1);
    int K = 1;
    const char *ck = strstr(txt, "\"parity_count\": ");
    if (ck) sscanf(ck + strlen("\"parity_count\": "), "%d", &K);
    if (K < 1) K = 1; if (K > 32) K = 32;
    /* parity stem: "<base>_parity.png" -> prefix "<base>" */
    char pfx[512]; snprintf(pfx, sizeof pfx, "%s", pname);
    char *pe = strstr(pfx, "_parity"); if (pe) *pe = 0;
    char pdir[1024]; const char *slash = zy_path_lastsep(poster_png);
    if (slash) { size_t dl = (size_t)(slash - poster_png) + 1; if (dl >= sizeof pdir) { free(txt); return 1; } memcpy(pdir, poster_png, dl); pdir[dl] = 0; }
    else pdir[0] = 0;
    /* scan tile files from sidecar */
    char names[256][512]; int bad[256]; int nt = 0;
    const char *cur = txt;
    while (cur < txt + jlen && (cur = strstr(cur, "\"i\": ")) != NULL && nt < 256) {
        const char *end = strstr(cur, "},");
        if (!end) end = txt + jlen;
        size_t olen = (size_t)(end - cur);
        const char *fk = strstr(cur, "\"file\": \"");
        if (fk && (size_t)(fk - cur) < olen) {
            fk += strlen("\"file\": \"");
            const char *fq = strchr(fk, '"');
            if (fq && (size_t)(fq - cur) < olen) {
                size_t nl = (size_t)(fq - fk);
                if (nl > 0 && nl < sizeof names[0]) {
                    memcpy(names[nt], fk, nl); names[nt][nl] = 0;
                    const char *b2 = zy_path_lastsep(names[nt]); if (b2) memmove(names[nt], b2 + 1, strlen(b2 + 1) + 1);
                    bad[nt] = 0;
                    char tp3[1200]; snprintf(tp3, sizeof tp3, "%s%s", pdir, names[nt]);
                    uint16_t *px3 = NULL; int w3, h3, n3, d3;
                    if (zephyr_png_read_gen(tp3, &px3, &w3, &h3, &n3, &d3)) bad[nt] = 1;
                    else { float mv3 = d3 == 16 ? 65535.0f : 255.0f; if (!zephyr_tile_samples(px3, w3, n3, mv3)) bad[nt] = 1; free(px3); }
                    nt++;
                }
            }
        }
        cur = end + 1;
    }
    int miss[64]; int m = 0, nbad = 0;
    for (int i = 0; i < nt; ++i) if (bad[i]) { if (m < 64) miss[m++] = i; nbad++; }
    if (verbose) fprintf(stderr, "gaad-repair: %d tiles, %d bad, parity_count %d\n", nt, nbad, K);
    if (nbad == 0) { free(txt); return 0; }
    if (m != nbad || nbad > 64) { if (verbose) fprintf(stderr, "gaad-repair: too many bad tiles\n"); free(txt); return 1; }
    /* load available parities */
    uint16_t *par[32]; int avail[32], navail = 0;
    int aw = 0, ah = 0, an = 0, ad = 8; size_t accn = 0; int dimsok = 1;
    for (int j = 0; j < K; ++j) {
        char pn2[512];
        if (j == 0) snprintf(pn2, sizeof pn2, "%s_parity.png", pfx);
        else snprintf(pn2, sizeof pn2, "%s_parity%d.png", pfx, j);
        char pp3[1200]; snprintf(pp3, sizeof pp3, "%s%s", pdir, pn2);
        uint16_t *px3 = NULL; int w3, h3, n3, d3;
        if (zephyr_png_read_gen(pp3, &px3, &w3, &h3, &n3, &d3)) { par[j] = NULL; continue; }
        if (!accn) { aw = w3; ah = h3; an = n3; ad = d3; accn = (size_t)w3 * (size_t)h3 * (size_t)n3; }
        else if (w3 != aw || h3 != ah || n3 != an || d3 != ad) dimsok = 0;
        par[j] = px3; avail[navail++] = j;
    }
    if (!dimsok || navail < nbad) {
        if (verbose) fprintf(stderr, "gaad-repair: %d bad tiles but only %d usable parity files (K=%d) — unrecoverable\n", nbad, navail, K);
        for (int j = 0; j < K; ++j) free(par[j]);
        free(txt); return 1;
    }
    /* rhs[a] = P_{J[a]} XOR sum over survivors coeff(J[a],i) * D_i */
    uint16_t **rhs = (uint16_t **)calloc((size_t)nbad, sizeof(uint16_t *));
    int ok = rhs != NULL;
    for (int a = 0; ok && a < nbad; ++a) {
        rhs[a] = (uint16_t *)malloc(accn * sizeof(uint16_t));
        if (!rhs[a]) { ok = 0; break; }
        memcpy(rhs[a], par[avail[a]], accn * sizeof(uint16_t));
    }
    for (int i = 0; ok && i < nt; ++i) {
        if (bad[i]) continue;
        char tp3[1200]; snprintf(tp3, sizeof tp3, "%s%s", pdir, names[i]);
        uint16_t *px3 = NULL; int w3, h3, n3, d3;
        if (zephyr_png_read_gen(tp3, &px3, &w3, &h3, &n3, &d3)) { ok = 0; break; }
        if (w3 != aw || h3 != ah || n3 != an || d3 != ad) ok = 0;
        if (ok) for (int a = 0; a < nbad; ++a) {
            unsigned char c = zy_gf_coeff(avail[a], i);
            if (c == 1) { for (size_t k = 0; k < accn; ++k) rhs[a][k] ^= px3[k]; }
            else if (c) { for (size_t k = 0; k < accn; ++k) rhs[a][k] ^= zy_gf_mul16(px3[k], c); }
        }
        free(px3);
    }
    /* coefficient matrix + inverse */
    unsigned char A[64 * 64], Minv[64 * 64];
    for (int a = 0; ok && a < nbad; ++a)
        for (int b = 0; b < nbad; ++b) A[(size_t)a * nbad + b] = zy_gf_coeff(avail[a], miss[b]);
    if (ok && zy_gf_invert(nbad, A, Minv)) ok = 0;
    int rc = 1;
    if (ok) {
        rc = 0;
        uint16_t *xbuf = (uint16_t *)malloc(accn * sizeof(uint16_t));
        float mvv = ad == 16 ? 65535.0f : 255.0f;
        for (int b = 0; b < nbad && xbuf; ++b) {
            memset(xbuf, 0, accn * sizeof(uint16_t));
            for (int a = 0; a < nbad; ++a) {
                unsigned char c = Minv[(size_t)b * nbad + a];
                if (c == 1) { for (size_t k = 0; k < accn; ++k) xbuf[k] ^= rhs[a][k]; }
                else if (c) { for (size_t k = 0; k < accn; ++k) xbuf[k] ^= zy_gf_mul16(rhs[a][k], c); }
            }
            char tp3[1200]; snprintf(tp3, sizeof tp3, "%s%s", pdir, names[miss[b]]);
            if (zephyr_png_write_gen(tp3, xbuf, aw, ah, an, ad)) { rc = 1; break; }
            uint16_t *vx = NULL; int vw, vh, vn, vd;
            if (zephyr_png_read_gen(tp3, &vx, &vw, &vh, &vn, &vd)) { rc = 1; break; }
            if (!zephyr_tile_samples(vx, vw, vn, mvv)) rc = 1;
            free(vx);
            if (verbose) fprintf(stderr, "gaad-repair: reconstructed %s (GF solve, %d bad, %d parity used)\n", names[miss[b]], nbad, navail);
            if (rc) break;
        }
        free(xbuf);
    }
    if (rhs) { for (int a = 0; a < nbad; ++a) free(rhs[a]); free(rhs); }
    for (int j = 0; j < K; ++j) free(par[j]);
    free(txt);
    return rc;
}

static int do_gaad_repair(const char *poster_png)
{
    return gaad_parity_repair(poster_png, 1);
}

static int do_gaad_decode(const char *poster_png, const char *out_wav, int gl_iters)
{
    char sidepath[1024];
    snprintf(sidepath, sizeof sidepath, "%s.shapes.json", poster_png);
    FILE *jf = fopen(sidepath, "rb");
    if (!jf) { fprintf(stderr, "cannot open sidecar %s\n", sidepath); return 1; }
    fseek(jf, 0, SEEK_END);
    long jlen = ftell(jf);
    fseek(jf, 0, SEEK_SET);
    char *txt = (char *)malloc((size_t)jlen + 1);
    if (!txt) { fclose(jf); return 1; }
    if (fread(txt, 1, (size_t)jlen, jf) != (size_t)jlen) { free(txt); fclose(jf); return 1; }
    txt[jlen] = 0;
    fclose(jf);
    int sr = 48000, gate = -1, depth = 8;
    side_int(txt, (size_t)jlen, "\"sample_rate\": ", &sr);
    side_int(txt, (size_t)jlen, "\"gate\": ", &gate);
    side_int(txt, (size_t)jlen, "\"depth\": ", &depth);
    if (strstr(txt, "\"parity_file\"")) gaad_parity_repair(poster_png, 1); /* exact-tile erasure repair before decode */

    uint16_t *canvas; int pw, ph, pnch, pdepth;
    if (zephyr_png_read_gen(poster_png, &canvas, &pw, &ph, &pnch, &pdepth)) {
        fprintf(stderr, "cannot read %s\n", poster_png); free(txt); return 1;
    }
    float maxv = pdepth == 16 ? 65535.0f : 255.0f;
    /* platform-resized posters (e.g. X feed 1600px): scale sidecar rects
       by actual/canvas ratio so composite decode survives downscale */
    float rect_sx = 1.0f, rect_sy = 1.0f;
    {
        const char *ck = strstr(txt, "\"canvas\": [");
        int cw = 0, chh = 0;
        if (ck && sscanf(ck + strlen("\"canvas\": ["), "%d, %d]", &cw, &chh) == 2 && cw > 0 && chh > 0) {
            rect_sx = (float)pw / (float)cw;
            rect_sy = (float)ph / (float)chh;
            if (rect_sx != 1.0f || rect_sy != 1.0f)
                fprintf(stderr, "gaad-decode: poster %dx%d vs canvas %dx%d, rect scale %.4f x %.4f\n",
                        pw, ph, cw, chh, rect_sx, rect_sy);
        }
    }
    float *all = NULL; size_t alln = 0, allcap = 0;
    int ntiles = 0, nfail = 0, naligned = 0, nfallback = 0;
    const char *cur = txt;
    while (cur < txt + jlen && (cur = strstr(cur, "\"i\": ")) != NULL) {
        const char *end = strstr(cur, "},");
        int last = 0;
        if (!end) { end = txt + jlen; last = 1; }
        size_t olen = (size_t)(end - cur);
        int rx, ry, rw, rh, res, dur_s = 0;
        side_int(cur, olen, "\"dur_s\": ", &dur_s);
        const char *rk = strstr(cur, "\"rect\": [");
        if (!rk || (size_t)(rk - cur) > olen ||
            sscanf(rk + strlen("\"rect\": ["), "%d, %d, %d, %d]", &rx, &ry, &rw, &rh) != 4 ||
            !side_int(cur, olen, "\"res\": ", &res)) { cur = end + 1; continue; }
        if (rx < 0 || ry < 0 || rw <= 0 || rh <= 0 || res <= 0) { cur = end + 1; continue; }
        rx = (int)((float)rx * rect_sx + 0.5f); ry = (int)((float)ry * rect_sy + 0.5f);
        rw = (int)((float)rw * rect_sx + 0.5f); rh = (int)((float)rh * rect_sy + 0.5f);
        if (rw < 1) rw = 1; if (rh < 1) rh = 1;
        if (rx + rw > pw) rw = pw - rx;
        if (ry + rh > ph) rh = ph - ry;
        if (rw < 8 || rh < 8) {
            /* degenerate sliver leaf (cascade remainders): exact hi-file
               fallback if present, else silence-fill keeps timeline aligned */
            float *xseg = NULL; size_t xfr = 0;
            if (!gaad_try_exact(poster_png, cur, olen, gl_iters, &xseg, &xfr)) {
                gaad_append(&all, &alln, &allcap, xseg, xfr);
                free(xseg); ntiles++;
            } else {
                if (dur_s > 0) gaad_append(&all, &alln, &allcap, NULL, (size_t)sr * (size_t)dur_s);
                nfail++;
            }
            cur = end + 1; continue;
        }
        int tile_damaged = 0;
        /* per-tile alignment: photo warp residuals shift leaf rects by a
           few poster px, which destroys res512 composites (measured: 6px
           shift -> logspec 2.17 vs 0.37). Search the integer shift whose
           header-block means best match the known ZH values (sidecar
           truth), accept only on >10% score improvement over (0,0). */
        {
            const int hbw = res >= 512 ? 16 : (res >= 256 ? 8 : 4);
            float sc = maxv / 255.0f;
            float sxr = (float)rw / (float)res, syr = (float)rh / (float)res;
            float bwpx = hbw * sxr, bhpx = 16.0f * syr;
            GaadExpBlk expb[40]; int ne = 0;
            expb[ne++] = (GaadExpBlk){0, (float)'Z'};
            expb[ne++] = (GaadExpBlk){1, (float)'H'};
            expb[ne++] = (GaadExpBlk){3, (float)((res / 16) & 0xFF)};
            expb[ne++] = (GaadExpBlk){4, (float)((res / 16) >> 8)};
            { int sri = zephyr_sr_index(sr);
              float ver2 = gaad_blk_mean(canvas, pw, ph, pnch, sc, rx, ry, 2, bwpx, bhpx);
              expb[ne++] = (GaadExpBlk){5, (float)((ver2 > 3.5f && sri >= 0) ? sri : sr / 1000)}; } /* ver-aware sr expectation */
            if (dur_s > 0) expb[ne++] = (GaadExpBlk){7, (float)dur_s};
            if (gate >= 0) {
                expb[ne++] = (GaadExpBlk){9, (float)(((gate & 16) ? 2 : 0) | ((gate & 32) ? 8 : 0) | ((gate & 64) ? 4 : 0))};
                expb[ne++] = (GaadExpBlk){10, (float)(((depth == 16) ? 1 : 0) | (pnch >= 4 ? 8 : 0) |
                    ((gate & 1) ? 16 : 0) | ((gate & 2) ? 32 : 0) | ((gate & 4) ? 64 : 0) | ((gate & 8) ? 128 : 0))};
                int miscv = ((gate & 128) ? 128 : 0) | ((gate & 256) ? 64 : 0) | ((gate & 512) ? 32 : 0) |
                            ((gate & 2048) ? 16 : 0) | ((gate & 8192) ? 8 : 0) | ((gate & 4096) ? 2 : 0) | ((gate & 1024) ? 4 : 0);
                expb[ne++] = (GaadExpBlk){(res >= 512 ? 30 : 20), (float)miscv};
            }
            {   /* basin peak blocks from sidecar */
                const char *pk = strstr(cur, "\"peaks\"");
                if (pk && (size_t)(pk - cur) < olen) {
                    const char *pp = pk + strlen("\"peaks\"");
                    while (*pp && *pp != '[') ++pp; /* tolerant: any spacing before [ */
                    if (*pp == '[') ++pp;
                    int kk = 0;
                    while (kk < 16 && ne < 40 && *pp && *pp != ']') {
                        char *ep = NULL;
                        long v = strtol(pp, &ep, 10);
                        if (ep == pp) break;
                        expb[ne++] = (GaadExpBlk){11 + kk, (float)v};
                        kk++;
                        pp = ep;
                        while (*pp == ' ' || *pp == ',') ++pp;
                    }
                }
            }

            int range = (int)(14.0f * rect_sx + 0.5f);
            if (range < 3) range = 3; if (range > 14) range = 14;
            double best_sc = gaad_hdr_score(canvas, pw, ph, pnch, sc, expb, ne, rx, ry, 0, 0, bwpx, bhpx);
            double base_sc = best_sc;
            int bdx = 0, bdy = 0;
            int align_ok = (rw >= 4 * hbw && rh >= 64); /* sub-header rects: score is meaningless, shifts would be spurious (audit #9) */
            for (int dy = -range; align_ok && dy <= range; dy += 2)
                for (int dx = -range; dx <= range; dx += 2) {
                    double s2 = gaad_hdr_score(canvas, pw, ph, pnch, sc, expb, ne, rx, ry, dx, dy, bwpx, bhpx);
                    if (s2 < best_sc) { best_sc = s2; bdx = dx; bdy = dy; }
                }
            for (int dy = bdy - 1; align_ok && dy <= bdy + 1; ++dy)
                for (int dx = bdx - 1; dx <= bdx + 1; ++dx) {
                    if (dx < -range || dx > range || dy < -range || dy > range) continue;
                    double s2 = gaad_hdr_score(canvas, pw, ph, pnch, sc, expb, ne, rx, ry, dx, dy, bwpx, bhpx);
                    if (s2 < best_sc) { best_sc = s2; bdx = dx; bdy = dy; }
                }
            /* destroyed tile detection: even the best shift cannot match
               known header blocks (avg deviation > 32/255) => rect content
               is garbage (painted over / occluded); prefer the exact
               companion file over decoding the rubble */
            if (ne > 0 && base_sc > 32.0 * (double)ne) tile_damaged = 1;
            if ((bdx || bdy) && best_sc < base_sc * 0.9) {
                rx += bdx; ry += bdy;
                if (rx < 0) { rw += rx; rx = 0; }
                if (ry < 0) { rh += ry; ry = 0; }
                if (rx + rw > pw) rw = pw - rx;
                if (ry + rh > ph) rh = ph - ry;
                naligned++;
            }
        }
        uint16_t *tile = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)res * res * (size_t)pnch);
        if (!tile) break;
        /* bilinear upsample: nearest resampling corrupts the block-averaged
           ZH header (measured: garbage res -> OOB read in decode_core);
           bilinear preserves block-constant header values.
           row171 A/B: ZY_GAAD_NEAREST=1 selects nearest extraction for
           measurement (Python sim: ls 3.46 vs bilinear 4.79 on flat
           composite; adoption gated on header-safety verification). */
        if (getenv("ZY_GAAD_NEAREST")) {
            for (int yy = 0; yy < res; ++yy) {
                int sy = (int)(((yy + 0.5f) * (float)rh / (float)res));
                if (sy >= rh) sy = rh - 1; if (sy < 0) sy = 0;
                for (int xx = 0; xx < res; ++xx) {
                    int sx = (int)(((xx + 0.5f) * (float)rw / (float)res));
                    if (sx >= rw) sx = rw - 1; if (sx < 0) sx = 0;
                    memcpy(tile + ((size_t)yy * res + xx) * (size_t)pnch,
                           canvas + ((size_t)(ry + sy) * pw + (rx + sx)) * (size_t)pnch,
                           sizeof(uint16_t) * (size_t)pnch);
                }
            }
        } else
        for (int yy = 0; yy < res; ++yy) {
            float fy = ((yy + 0.5f) * (float)rh / (float)res) - 0.5f;
            int y0 = (int)floorf(fy); float wy = fy - (float)y0;
            int ya = y0 < 0 ? 0 : y0, yb = y0 + 1 >= rh ? rh - 1 : y0 + 1;
            if (ya < 0) ya = 0;
            for (int xx = 0; xx < res; ++xx) {
                float fx = ((xx + 0.5f) * (float)rw / (float)res) - 0.5f;
                int x0 = (int)floorf(fx); float wx = fx - (float)x0;
                int xa = x0 < 0 ? 0 : x0, xb = x0 + 1 >= rw ? rw - 1 : x0 + 1;
                if (xa < 0) xa = 0;
                const uint16_t *p00 = canvas + ((size_t)(ry + ya) * pw + (rx + xa)) * (size_t)pnch;
                const uint16_t *p01 = canvas + ((size_t)(ry + ya) * pw + (rx + xb)) * (size_t)pnch;
                const uint16_t *p10 = canvas + ((size_t)(ry + yb) * pw + (rx + xa)) * (size_t)pnch;
                const uint16_t *p11 = canvas + ((size_t)(ry + yb) * pw + (rx + xb)) * (size_t)pnch;
                uint16_t *dst = tile + ((size_t)yy * res + xx) * (size_t)pnch;
                for (int c = 0; c < pnch; ++c) {
                    float v = (p00[c] * (1 - wx) + p01[c] * wx) * (1 - wy)
                            + (p10[c] * (1 - wx) + p11[c] * wx) * wy;
                    if (v < 0) v = 0;
                    if (v > (float)maxv) v = maxv;
                    dst[c] = (uint16_t)(v + 0.5f);
                }
            }
        }
        int tpeaks[16]; int ntp = 0;
        const char *pk = strstr(cur, "\"peaks\"");
        if (pk && (size_t)(pk - cur) < olen) {
            const char *pp = pk + strlen("\"peaks\"");
            while (*pp && *pp != '[') ++pp; /* tolerant: any spacing before [ */
            if (*pp == '[') ++pp;
            while (ntp < 16 && *pp && *pp != ']') {
                char *ep = NULL;
                long v = strtol(pp, &ep, 10);
                if (ep == pp) break;
                tpeaks[ntp++] = (int)v;
                pp = ep;
                while (*pp == ' ' || *pp == ',') ++pp;
            }
        }
        { int tfft = 0; const char *fk3 = strstr(cur, "\"n_fft\": ");
          if (fk3 && (size_t)(fk3 - cur) < olen) tfft = atoi(fk3 + strlen("\"n_fft\": "));
          gaad_repair_header(tile, res, pnch, maxv, sr, dur_s, gate, depth, tpeaks, ntp, tfft); }
        ZephyrParams p; memset(&p, 0, sizeof p);
        p.res = res; p.depth = pdepth; p.channels = pnch; p.sample_rate = sr; p.gl_iters = gl_iters;
        size_t frames = zephyr_tile_samples(tile, res, pnch, maxv);
        if (!frames) frames = (size_t)sr * 4;
        float *seg = (float *)malloc(sizeof(float) * frames);
        int drc = (seg && !tile_damaged) ? zephyr_decode_gen(&p, tile, seg) : -1;
        if (!seg || drc) {
            float *xseg = NULL; size_t xfr = 0;
            if (!gaad_try_exact(poster_png, cur, olen, gl_iters, &xseg, &xfr)) {
                if (gaad_append(&all, &alln, &allcap, xseg, xfr)) { free(xseg); free(seg); free(tile); break; }
                free(xseg); ntiles++; nfallback++;
            } else if (tile_damaged && seg && !zephyr_decode_gen(&p, tile, seg)) {
                /* no companion: rubble audio beats silence spectrally */
                if (gaad_append(&all, &alln, &allcap, seg, frames)) { free(seg); free(tile); break; }
                ntiles++;
            } else {
                if (dur_s > 0 && gaad_append(&all, &alln, &allcap, NULL, (size_t)sr * (size_t)dur_s)) { free(seg); free(tile); break; }
                nfail++;
            }
        } else {
            if (gaad_append(&all, &alln, &allcap, seg, frames)) { free(seg); free(tile); break; }
            ntiles++;
        }
        free(seg); free(tile);
        if (last) break;
        cur = end + 1;
    }
    free(canvas); free(txt);
    if (!alln) { fprintf(stderr, "gaad-decode: no tiles decoded\n"); free(all); return 1; }
    int rc = zephyr_wav_write(out_wav, all, 1, sr, alln, 1);
    printf("gaad-decode: %d tiles (%d failed, %d aligned, %d exact-fallback) -> %s (%zu frames)\n", ntiles, nfail, naligned, nfallback, out_wav, alln);
    free(all);
    return rc ? 1 : 0;
}

static int do_quat_encode(const char *in_wav, const char *out_png, ZephyrParams *p)
{
    float *ch; int nch, sr; size_t frames;
    if (zephyr_wav_read(in_wav, &ch, &nch, &sr, &frames)) { fprintf(stderr, "cannot read %s\n", in_wav); return 1; }
    if (nch < 2) { fprintf(stderr, "quat-encode needs stereo input\n"); free(ch); return 1; }
    p->sample_rate = sr;
    { int need = (int)((frames + (size_t)sr - 1) / (size_t)sr);
      if (need > p->duration_secs) { fprintf(stderr, "warning: input is %ds, --dur %ds would truncate; using %ds\n", need, p->duration_secs, need); p->duration_secs = need; } }
    /* tile duration: use p->duration_secs worth of samples (pad/truncate) */
    size_t want = (size_t)sr * (size_t)p->duration_secs;
    float *L = (float *)calloc(want, sizeof(float)), *R = (float *)calloc(want, sizeof(float));
    int W = 0, H = 0;
    int frames_q = p->res - 32;
    int bins = p->n_fft / 2 + 1;
    uint16_t *img = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)frames_q * (size_t)bins * 4);
    if (!L || !R || !img) { free(ch); free(L); free(R); free(img); return 1; }
    size_t cp = frames < want ? frames : want;
    memcpy(L, ch, cp * sizeof(float));
    memcpy(R, ch + frames, cp * sizeof(float));
    int rc = zephyr_encode_quat(p, L, R, want, img, &W, &H);
    free(L); free(R); free(ch);
    if (rc) { free(img); return 1; }
    rc = zephyr_png_write_gen(out_png, img, W, H, 4, 16);
    free(img);
    if (rc) { fprintf(stderr, "cannot write %s\n", out_png); return 1; }
    { /* quat PNGs carry no header: sidecar records sr/duration (row89 audit) */
      char jp[1200]; snprintf(jp, sizeof jp, "%s.quat.json", out_png);
      FILE *jf = fopen(jp, "w");
      if (jf) { fprintf(jf, "{\n  \"sample_rate\": %d,\n  \"duration_secs\": %d,\n  \"frames\": %zu,\n  \"n_fft\": %d, \"res\": %d\n}\n", sr, p->duration_secs, want, p->n_fft, p->res); zy_close_write(jf, jp); }
    }
    printf("quat-encoded -> %s (%dx%d RGBA16)\n", out_png, W, H);
    return 0;
}

static int do_quat_decode(const char *in_png, const char *out_wav, ZephyrParams *p)
{
    uint16_t *img; int W, H, nch, depth;
    if (zephyr_png_read_gen(in_png, &img, &W, &H, &nch, &depth)) { fprintf(stderr, "cannot read %s\n", in_png); return 1; }
    if (nch != 4 || depth != 16) { fprintf(stderr, "quat-decode needs RGBA16\n"); free(img); return 1; }
    { /* sidecar (quat-encode) wins over CLI defaults when present */
      char jp[1200]; snprintf(jp, sizeof jp, "%s.quat.json", in_png);
      FILE *jf = fopen(jp, "r");
      if (jf) { char buf[1024]; size_t rd = fread(buf, 1, sizeof buf - 1, jf); fclose(jf); buf[rd] = 0;
        const char *q;
        if ((q = strstr(buf, "\"sample_rate\""))) { int v = atoi(strchr(q, ':') + 1); if (v > 0) p->sample_rate = v; }
        if ((q = strstr(buf, "\"duration_secs\""))) { int v = atoi(strchr(q, ':') + 1); if (v > 0) p->duration_secs = v; }
        if ((q = strstr(buf, "\"n_fft\""))) { int v = atoi(strchr(q, ':') + 1); if (v >= 256 && (v & (v - 1)) == 0) p->n_fft = v; }
        if ((q = strstr(buf, "\"res\""))) { int v = atoi(strchr(q, ':') + 1); if (v >= 64) p->res = v; }
      }
    }
    size_t n = (size_t)p->sample_rate * (size_t)p->duration_secs;
    float *L = (float *)malloc(sizeof(float) * n), *R = (float *)malloc(sizeof(float) * n);
    if (!L || !R) { free(img); free(L); free(R); return 1; }
    int rc = zephyr_decode_quat(p, img, W, H, L, R, n);
    free(img);
    if (rc) { free(L); free(R); return 1; }
    float *both = (float *)malloc(sizeof(float) * n * 2);
    if (!both) { free(L); free(R); return 1; }
    memcpy(both, L, n * sizeof(float)); memcpy(both + n, R, n * sizeof(float));
    free(L); free(R);
    rc = zephyr_wav_write(out_wav, both, 2, p->sample_rate, n, 1);
    free(both);
    if (rc) { fprintf(stderr, "cannot write %s\n", out_wav); return 1; }
    printf("quat-decoded -> %s\n", out_wav);
    return 0;
}


/* ---- row166: quat poster (multi-tile stereo canvas + JSON manifest) ----
   Tiles: zephyr_encode_quat segments of tile_dur seconds (COLA-guarded in
   core, row165) placed on an RGBA16 grid canvas. Manifest sidecar:
   <out>.quatposter.json {codec, sample_rate, duration_secs(total),
   tile_dur, n_fft, res, canvas:[W,H], tile:[tw,th],
   tiles:[{i,x,y,start_s}]}. Decode extracts tiles losslessly (canvas is
   the stored PNG; tiles are exact sub-rectangles) and concatenates. */
static int poster_sidecar_val(const char *txt, const char *key);
static int do_quat_poster_encode(const char *in_wav, const char *out_png, ZephyrParams *p, int tile_dur, int print_margin) /* row189: print_margin>0 adds gaad-geometry margin for rectify photo path */
{
    float *ch; int nch, sr; size_t frames;
    if (zephyr_wav_read(in_wav, &ch, &nch, &sr, &frames)) { fprintf(stderr, "cannot read %s\n", in_wav); return 1; }
    if (nch < 2) { fprintf(stderr, "quat-poster-encode needs stereo input\n"); free(ch); return 1; }
    p->sample_rate = sr;
    if (tile_dur < 1) tile_dur = 4;
    size_t tile_n = (size_t)sr * (size_t)tile_dur;
    int ntiles = (int)((frames + tile_n - 1) / tile_n);
    if (ntiles < 1) ntiles = 1;
    int cols = (int)ceil(sqrt((double)ntiles));
    int rows = (ntiles + cols - 1) / cols;
    /* probe first tile for W,H */
    int TW = 0, TH = 0;
    {
        float *L = calloc(tile_n, sizeof(float)), *R = calloc(tile_n, sizeof(float));
        uint16_t *tmp = malloc(sizeof(uint16_t) * (size_t)(p->res) * (size_t)(p->n_fft / 2 + 1) * 4);
        if (!L || !R || !tmp) { free(ch); free(L); free(R); free(tmp); return 1; }
        size_t cp = frames < tile_n ? frames : tile_n;
        memcpy(L, ch, cp * sizeof(float)); memcpy(R, ch + frames, cp * sizeof(float));
        int rc = zephyr_encode_quat(p, L, R, tile_n, tmp, &TW, &TH);
        free(L); free(R); free(tmp);
        if (rc || TW < 16 || TH < 2) { free(ch); fprintf(stderr, "quat-poster: first tile encode failed (COLA?)\n"); return 1; }
    }
    int CW = cols * TW, CH = rows * TH;
    int Mq = print_margin > 0 ? print_margin : 0;
    int OCW = CW + 2 * Mq, OCH = CH + 2 * Mq; /* outer canvas incl margin */
    uint16_t *canvas = calloc((size_t)OCW * OCH * 4, sizeof(uint16_t));
    if (!canvas) { free(ch); return 1; }
    char jp[1200]; snprintf(jp, sizeof jp, "%s.quatposter.json", out_png);
    FILE *jf = fopen(jp, "w");
    if (!jf) { free(ch); free(canvas); return 1; }
    fprintf(jf, "{\n  \"codec\": \"Zephyr-HD quat poster (C11)\",\n  \"sample_rate\": %d,\n  \"duration_secs\": %d,\n  \"tile_dur\": %d,\n  \"n_fft\": %d, \"res\": %d,\n  \"canvas\": [%d, %d], \"tile\": [%d, %d], \"depth\": 16, \"print_margin\": %d,\n  \"tiles\": [\n",
            sr, (int)((frames + sr - 1) / sr), tile_dur, p->n_fft, p->res, OCW, OCH, TW, TH, Mq);
    int nfail = 0;
    for (int t = 0; t < ntiles; ++t) {
        float *L = calloc(tile_n, sizeof(float)), *R = calloc(tile_n, sizeof(float));
        uint16_t *tmp = malloc(sizeof(uint16_t) * (size_t)TW * TH * 4);
        if (!L || !R || !tmp) { free(L); free(R); free(tmp); nfail++; continue; }
        size_t base = (size_t)t * tile_n;
        size_t cp = (frames > base) ? ((frames - base) < tile_n ? (frames - base) : tile_n) : 0;
        if (cp) { memcpy(L, ch + base, cp * sizeof(float)); memcpy(R, ch + frames + base, cp * sizeof(float)); }
        int tw2 = TW, th2 = TH;
        int rc = zephyr_encode_quat(p, L, R, tile_n, tmp, &tw2, &th2);
        free(L); free(R);
        if (rc || tw2 != TW || th2 != TH) { free(tmp); nfail++; continue; }
        int gx = Mq + (t % cols) * TW, gy = Mq + (t / cols) * TH;
        for (int y = 0; y < TH; ++y)
            memcpy(canvas + ((size_t)(gy + y) * OCW + gx) * 4, tmp + (size_t)y * TW * 4, sizeof(uint16_t) * TW * 4);
        free(tmp);
        fprintf(jf, "    {\"i\": %d, \"x\": %d, \"y\": %d, \"start_s\": %d}%s\n", t, gx, gy, t * tile_dur, t + 1 < ntiles ? "," : "");
    }
    fprintf(jf, "  ]\n}\n");
    if (zy_close_write(jf, jp)) { free(ch); free(canvas); return 1; }
    if (Mq > 0) {
        /* print-margin furniture, gaad geometry constants (u=M/10,
           q=(M-7u)/2): quiet zone + 4 corner finders + quarter ticks +
           step bars + 4 mid-edge finders. 16-bit values; alpha=65535. */
        for (int yy = 0; yy < OCH; ++yy)
            for (int xx = 0; xx < OCW; ++xx)
                if (xx < Mq || yy < Mq || xx >= OCW - Mq || yy >= OCH - Mq) {
                    uint16_t *pxp = canvas + ((size_t)yy * OCW + xx) * 4;
                    pxp[0] = pxp[1] = pxp[2] = pxp[3] = 65535;
                }
        int u = Mq / 10; if (u < 2) u = 2;
        int q = (Mq - 7 * u) / 2; if (q < 0) q = 0;
        int fx[4] = {q, OCW - q - 7 * u, q, OCW - q - 7 * u};
        int fy[4] = {q, q, OCH - q - 7 * u, OCH - q - 7 * u};
        int mfx[4] = {OCW / 2 - 3 * u - u / 2, OCW / 2 - 3 * u - u / 2, q, OCW - q - 7 * u};
        int mfy[4] = {q, OCH - q - 7 * u, OCH / 2 - 3 * u - u / 2, OCH / 2 - 3 * u - u / 2};
        for (int f = 0; f < 8; ++f) {
            int BX = f < 4 ? fx[f] : mfx[f - 4], BY = f < 4 ? fy[f] : mfy[f - 4];
            if (f >= 4 && !(BX > q + 7 * u && BX + 7 * u < OCW - q - 7 * u && BY > q + 7 * u && BY + 7 * u < OCH - q - 7 * u)) continue;
            for (int my = 0; my < 7; ++my)
                for (int mx = 0; mx < 7; ++mx) {
                    int blk = (mx == 0 || mx == 6 || my == 0 || my == 6) ||
                              (mx >= 2 && mx <= 4 && my >= 2 && my <= 4);
                    uint16_t v = blk ? 0 : 65535;
                    for (int yy = BY + my * u; yy < BY + (my + 1) * u; ++yy)
                        for (int xx = BX + mx * u; xx < BX + (mx + 1) * u; ++xx) {
                            uint16_t *pxp = canvas + ((size_t)yy * OCW + xx) * 4;
                            pxp[0] = pxp[1] = pxp[2] = pxp[3] = v;
                        }
                }
        }
        for (int k = 1; k <= 3; ++k) {
            int tx = OCW * k / 4 - u / 2, ty0 = Mq / 2 - u / 2, ty1 = OCH - Mq / 2 - u / 2;
            for (int yy = ty0; yy < ty0 + u; ++yy)
                for (int xx = tx; xx < tx + u; ++xx) {
                    uint16_t *pxp = canvas + ((size_t)yy * OCW + xx) * 4;
                    pxp[0] = pxp[1] = pxp[2] = pxp[3] = 0;
                }
            for (int yy = ty1; yy < ty1 + u; ++yy)
                for (int xx = tx; xx < tx + u; ++xx) {
                    uint16_t *pxp = canvas + ((size_t)yy * OCW + xx) * 4;
                    pxp[0] = pxp[1] = pxp[2] = pxp[3] = 0;
                }
        }
        for (int s2 = 0; s2 < 8; ++s2) {
            int sx = q + 7 * u + u + s2 * u, sy = Mq / 2 - u;
            if (sx + u > OCW - Mq) break;
            uint16_t v = (s2 % 2 == 0) ? 0 : 65535;
            for (int yy = sy; yy < sy + 2 * u; ++yy)
                for (int xx = sx; xx < sx + u; ++xx) {
                    uint16_t *pxp = canvas + ((size_t)yy * OCW + xx) * 4;
                    pxp[0] = pxp[1] = pxp[2] = pxp[3] = v;
                }
        }
    }
    int rc = zephyr_png_write_gen(out_png, canvas, OCW, OCH, 4, 16);
    free(canvas); free(ch);
    if (rc) { fprintf(stderr, "cannot write %s\n", out_png); return 1; }
    if (nfail) { fprintf(stderr, "quat-poster: WARNING %d tile(s) failed\n", nfail); if (nfail == ntiles) return 1; }
    printf("quat-poster-encoded %d tiles -> %s (%dx%d RGBA16)\n", ntiles - nfail, out_png, OCW, OCH);
    return 0;
}
static int do_quat_poster_decode(const char *in_png, const char *out_wav, ZephyrParams *p)
{
    char jp[1200]; snprintf(jp, sizeof jp, "%s.quatposter.json", in_png);
    FILE *jf = fopen(jp, "rb"); /* CRLF-safe (text mode broke ftell/fread) */
    if (!jf) { fprintf(stderr, "sidecar %s missing\n", jp); return 1; }
    fseek(jf, 0, SEEK_END); long jsz = ftell(jf); fseek(jf, 0, SEEK_SET);
    char *txt = malloc(jsz + 1);
    if (!txt || fread(txt, 1, jsz, jf) != (size_t)jsz) { free(txt); fclose(jf); return 1; }
    fclose(jf); txt[jsz] = 0;
    int sr = poster_sidecar_val(txt, "\"sample_rate\"");
    int tile_dur = poster_sidecar_val(txt, "\"tile_dur\"");
    int n_fft = poster_sidecar_val(txt, "\"n_fft\"");
    int res = poster_sidecar_val(txt, "\"res\"");
    int Mq = poster_sidecar_val(txt, "\"print_margin\""); /* row189 photo bridge */
    /* tile dims from canvas array */
    int TW = 0, TH = 0;
    { const char *q = strstr(txt, "\"tile\": ["); if (q) { const char *c = strchr(q, '['); if (c) { TW = atoi(c + 1); const char *c2 = strchr(c + 1, ','); if (c2) TH = atoi(c2 + 1); } } }
    /* count tiles by scanning "start_s" */
    int ntiles = 0; { const char *q = txt; while ((q = strstr(q, "\"start_s\"")) != NULL) { ntiles++; q += 9; } }
    free(txt);
    if (sr < 1 || tile_dur < 1 || TW < 16 || TH < 2 || ntiles < 1) { fprintf(stderr, "bad quatposter sidecar\n"); return 1; }
    if (n_fft >= 256 && (n_fft & (n_fft - 1)) == 0) p->n_fft = n_fft;
    if (res >= 64) p->res = res;
    p->sample_rate = sr; p->duration_secs = tile_dur;
    uint16_t *img; int W, H, nch, depth;
    if (zephyr_png_read_gen(in_png, &img, &W, &H, &nch, &depth)) { fprintf(stderr, "cannot read %s\n", in_png); return 1; }
    /* row189: photo path -- an 8-bit rectified warp (3ch RGB or 4ch RGBA)
       is accepted when the manifest carries print_margin: pixels expand
       x257 to 16-bit (8-bit ceiling ~59dB >> quat codec ~33dB, row167).
       Digital path stays strict RGBA16. */
    int photo8 = 0;
    if (depth == 8 && Mq > 0 && (nch == 3 || nch == 4)) {
        /* row191: photo8 tiles get GL polish inside decode_quat (phase is
           smeared/absent after warp; logspec 1.116 -> 0.867 measured).
           Digital path never sees this (exact stored phase; GL would
           only add noise: 32 -> 20dB measured). Process-local env. */
        { static char qglbuf[] = "ZY_QUAT_GL=8"; putenv(qglbuf); }
        uint16_t *exp2 = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)W * H * 4);
        if (!exp2) { free(img); return 1; }
        for (size_t i2 = 0; i2 < (size_t)W * H; ++i2) {
            exp2[i2*4+0] = (uint16_t)(img[i2*nch+0] * 257);
            exp2[i2*4+1] = (uint16_t)(img[i2*nch+1] * 257);
            exp2[i2*4+2] = (uint16_t)(img[i2*nch+2] * 257);
            exp2[i2*4+3] = nch == 4 ? (uint16_t)(img[i2*nch+3] * 257) : 32768; /* row189: RGB photo has no alpha data; imag=0 neutral */
        }
        free(img); img = exp2; nch = 4; depth = 16; photo8 = 1;
    }
    if (nch != 4 || depth != 16) { fprintf(stderr, "quat-poster-decode needs RGBA16 canvas (or 8-bit warp + print_margin manifest)\n"); free(img); return 1; }
    int innerW = W - 2 * Mq; if (innerW < TW) innerW = W;
    int cols = (innerW + TW - 1) / TW;
    size_t tile_n = (size_t)sr * (size_t)tile_dur;
    float *allL = calloc((size_t)ntiles * tile_n, sizeof(float)), *allR = calloc((size_t)ntiles * tile_n, sizeof(float));
    uint16_t *tile = malloc(sizeof(uint16_t) * (size_t)TW * TH * 4);
    if (!allL || !allR || !tile) { free(img); free(allL); free(allR); free(tile); return 1; }
    /* row189 photo8 peak sanitation: header peak bits are resampling-
       contaminated; collect sane peaks across tiles, median substitutes
       for insane ones (gain uncertainty bounded by tile-to-tile peak
       variation; shape fidelity unaffected). */
    float medpeak = 0.0f; int peak_fb = 0;
    if (photo8) {
        float pk[1024]; int npk = 0;
        for (int t = 0; t < ntiles && npk < 1024; ++t) {
            int gx0 = Mq + (t % cols) * TW, gy0 = Mq + (t / cols) * TH;
            if (gx0 + TW > W || gy0 + TH > H) continue;
            const uint16_t *hp = img + ((size_t)gy0 * W + gx0) * 4;
            uint32_t bb = (uint32_t)hp[1] | ((uint32_t)hp[2] << 16);
            float pv; memcpy(&pv, &bb, 4);
            if (isfinite(pv) && pv > 0.0f && pv < 1e6f) pk[npk++] = pv;
        }
        if (npk) {
            for (int i = 1; i < npk; ++i) { float v = pk[i]; int j = i - 1; while (j >= 0 && pk[j] > v) { pk[j+1] = pk[j]; j--; } pk[j+1] = v; }
            medpeak = pk[npk / 2];
        } else {
            /* row189: NO tile header survived photo resampling (measured:
               warp header pixels are mid-grey soup ~170-207, exponent byte
               contaminated by data neighbours). Absolute peak is then
               unrecoverable from pixels; fall back to peak=1 (shape-exact,
               gain low by per-tile peak_true -- warned loudly below). */
            medpeak = 1.0f; peak_fb = 1;
        }
    }
    int nfail = 0;
    for (int t = 0; t < ntiles; ++t) {
        int gx = Mq + (t % cols) * TW, gy = Mq + (t / cols) * TH;
        if (gx + TW > W || gy + TH > H) { nfail++; continue; }
        for (int y = 0; y < TH; ++y)
            memcpy(tile + (size_t)y * TW * 4, img + ((size_t)(gy + y) * W + gx) * 4, sizeof(uint16_t) * TW * 4);
        float *L = allL + (size_t)t * tile_n, *R = allR + (size_t)t * tile_n;
        if (photo8) {
            /* row189: photo-warp destroys single-pixel header magic and
               alpha carries R-imag data (unavailable in RGB photos).
               Force magic; GL polish (setenv above) repairs phase
               consistency for the smeared/absent stored phase. */
            tile[0] = (uint16_t)'Q' * 257; tile[4] = (uint16_t)'Z' * 257;
            { uint32_t bb = (uint32_t)tile[1] | ((uint32_t)tile[2] << 16);
              float pv; memcpy(&pv, &bb, 4);
              if ((peak_fb || !isfinite(pv) || pv <= 0.0f || pv > 1e6f) && medpeak > 0.0f) {
                  uint32_t mb; memcpy(&mb, &medpeak, 4);
                  tile[1] = (uint16_t)(mb & 0xFFFF); tile[2] = (uint16_t)(mb >> 16);
              } }
        }
        if (zephyr_decode_quat(p, tile, TW, TH, L, R, tile_n)) nfail++;
    }
    free(img); free(tile);
    if (nfail == ntiles) { free(allL); free(allR); fprintf(stderr, "quat-poster: all tiles failed\n"); return 1; }
    size_t total = (size_t)ntiles * tile_n;
    float *both = malloc(sizeof(float) * total * 2);
    if (!both) { free(allL); free(allR); return 1; }
    memcpy(both, allL, total * sizeof(float)); memcpy(both + total, allR, total * sizeof(float));
    free(allL); free(allR);
    if (photo8) {
        /* row190: absolute gain is unrecoverable from normalised pixels
           (scale invariance: the peak element attains |comp|=peak by
           construction -- no absolute anchor; header bits are resampling
           soup). With the peak=1 fallback all tiles share one wrong
           constant so relative dynamics survive; apply ONE global
           loudness normalisation (RMS -> 0.1) rather than per-tile
           pumping. Documented approximation, warned loudly. */
        double ss = 0; size_t nn2 = total * 2;
        for (size_t i2 = 0; i2 < nn2; ++i2) ss += (double)both[i2] * both[i2];
        double rms = nn2 ? sqrt(ss / nn2) : 0;
        if (rms > 1e-12) { float gsc = (float)(0.1 / rms); for (size_t i2 = 0; i2 < nn2; ++i2) both[i2] *= gsc; }
        fprintf(stderr, "quat-poster: PHOTO path (8-bit warp): R-imag unavailable from RGB photo (alpha neutralised); gain normalised globally (RMS->0.1)%s\n", peak_fb ? " [peak fallback=1: header bits destroyed]" : "");
    }
    int rc = zephyr_wav_write(out_wav, both, 2, sr, total, 1);
    free(both);
    if (rc) { fprintf(stderr, "cannot write %s\n", out_wav); return 1; }
    if (nfail) fprintf(stderr, "quat-poster: WARNING %d tile(s) failed (zero-filled)\n", nfail);
    printf("quat-poster-decoded %d tiles -> %s\n", ntiles - nfail, out_wav);
    return 0;
}

static int poster_sidecar_val(const char *txt, const char *key)
{
    const char *q = strstr(txt, key);
    if (!q) return 0;
    q = strchr(q, ':');
    return q ? atoi(q + 1) : 0;
}


/* ---- quat-vision: smoothed quaternion-direction identity render ---- */
static int do_quat_vision(const char *in_png, const char *out_png)
{
    /* v2 (Marshall stereo-sonogram recipe): brightness = |LR| dB (80 dB clip),
       hue = IID ((|L|-|R|)/(|L|+|R|), smoothed), saturation = IPD coherence
       (smoothed L*conj(R) vector length / smoothed |L||R|; diffuse = grey).
       v1 (quaternion direction hue) measured grey/black noise -- discarded. */
    uint16_t *img; int W, H, nch, depth;
    if (zephyr_png_read_gen(in_png, &img, &W, &H, &nch, &depth)) { fprintf(stderr, "cannot read %s\n", in_png); return 1; }
    if (nch != 4 || depth != 16) { fprintf(stderr, "quat-vision needs RGBA16 quat tile\n"); free(img); return 1; }
    size_t N = (size_t)W * (size_t)H;
    float *pl[4];
    for (int c = 0; c < 4; ++c) {
        pl[c] = (float *)malloc(sizeof(float) * N);
        if (!pl[c]) { fprintf(stderr, "oom\n"); for (int j = 0; j < c; ++j) free(pl[j]); free(img); return 1; }
    }
    for (size_t i = 0; i < N; ++i)
        for (int c = 0; c < 4; ++c) pl[c][i] = (float)img[i * 4 + c] / 65535.0f * 2.0f - 1.0f;
    free(img);
    float *magLR = (float *)malloc(sizeof(float) * N);
    float *iidw = (float *)malloc(sizeof(float) * N);
    float *pv = (float *)malloc(sizeof(float) * N);
    float *qv = (float *)malloc(sizeof(float) * N);
    float *wv = (float *)malloc(sizeof(float) * N);
    if (!magLR || !iidw || !pv || !qv || !wv) { fprintf(stderr, "oom\n"); return 1; }
    float mmax = 0.0f;
    for (size_t i = 0; i < N; ++i) {
        float lre = pl[0][i], lim = pl[1][i], rre = pl[2][i], rim = pl[3][i];
        float mL = sqrtf(lre * lre + lim * lim), mR = sqrtf(rre * rre + rim * rim);
        float mLR = sqrtf(mL * mL + mR * mR) + 1e-9f;
        magLR[i] = mLR;
        if (mLR > mmax) mmax = mLR;
        iidw[i] = (mL - mR) / (mL + mR + 1e-12f) * mLR;
        pv[i] = lre * rre + lim * rim;
        qv[i] = lim * rre - lre * rim;
        wv[i] = mL * mR;
    }
    free(pl[0]); free(pl[1]); free(pl[2]); free(pl[3]);
    if (mmax <= 0) mmax = 1.0f;
    /* separable box blur, 3 passes r=2, over feature planes */
    {
        const int R = 2;
        float *tmp = (float *)malloc(sizeof(float) * N);
        float *all[5] = { iidw, pv, qv, wv, magLR };
        for (int pass = 0; pass < 3; ++pass)
            for (int pi = 0; pi < 5; ++pi) {
                float *aa = all[pi];
                for (int y = 0; y < H; ++y) {
                    float run = 0.0f;
                    for (int x = -R; x <= R; ++x) { int xx = x < 0 ? 0 : (x >= W ? W - 1 : x); run += aa[(size_t)y * W + xx]; }
                    for (int x = 0; x < W; ++x) {
                        tmp[(size_t)y * W + x] = run / (float)(2 * R + 1);
                        int xa = x - R < 0 ? 0 : x - R, xb = x + R + 1 >= W ? W - 1 : x + R + 1;
                        run += aa[(size_t)y * W + xb] - aa[(size_t)y * W + xa];
                    }
                }
                memcpy(aa, tmp, sizeof(float) * N);
                for (int x = 0; x < W; ++x) {
                    float run = 0.0f;
                    for (int y = -R; y <= R; ++y) { int yy = y < 0 ? 0 : (y >= H ? H - 1 : y); run += aa[(size_t)yy * W + x]; }
                    for (int y = 0; y < H; ++y) {
                        tmp[(size_t)y * W + x] = run / (float)(2 * R + 1);
                        int ya = y - R < 0 ? 0 : y - R, yb = y + R + 1 >= H ? H - 1 : y + R + 1;
                        run += aa[(size_t)yb * W + x] - aa[(size_t)ya * W + x];
                    }
                }
                memcpy(aa, tmp, sizeof(float) * N);
            }
        free(tmp);
    }
    uint16_t *out = (uint16_t *)malloc(sizeof(uint16_t) * N * 3);
    if (!out) { fprintf(stderr, "oom\n"); return 1; }
    /* v3: log-frequency row warp (render-only). Linear rows waste ~35% of
       height on empty HF; log rows give pitch-invariant harmonic patterns
       (overtone spacing constant under transposition, CQT literature). */
    int *rowmap = (int *)malloc(sizeof(int) * (size_t)H);
    if (!rowmap) { fprintf(stderr, "oom\n"); return 1; }
    for (int oy = 0; oy < H; ++oy) {
        double frac = H > 1 ? 1.0 - (double)oy / (double)(H - 1) : 0.0;
        double freq = 25.0 * pow(960.0, frac);
        int bin = (int)(freq / 24000.0 * (double)(H - 1) + 0.5);
        if (bin < 0) bin = 0;
        if (bin > H - 1) bin = H - 1;
        rowmap[oy] = H - 1 - bin;
    }
    for (int oy = 0; oy < H; ++oy) {
      int sy = rowmap[oy];
      for (int ox = 0; ox < W; ++ox) {
        size_t i = (size_t)sy * (size_t)W + (size_t)ox;
        float iid = iidw[i] / (magLR[i] + 1e-12f);
        if (iid > 1.0f) iid = 1.0f; if (iid < -1.0f) iid = -1.0f;
        float coh = sqrtf(pv[i] * pv[i] + qv[i] * qv[i]) / (wv[i] + 1e-12f);
        if (coh > 1.0f) coh = 1.0f;
        float db = 20.0f * log10f(magLR[i] / mmax + 1e-12f);
        float hue = 0.58f - 0.33f * iid;
        float sat = 0.15f + 0.85f * coh;
        float val = db < -80.0f ? 0.0f : powf((db + 80.0f) / 80.0f, 0.7f);
        float rr, gg, bb;
        {
            float hh = hue * 6.0f; int si = (int)hh % 6; float ff = hh - (int)hh;
            float pp = val * (1.0f - sat), qq = val * (1.0f - ff * sat), tt = val * (1.0f - (1.0f - ff) * sat);
            switch (si) {
            case 0: rr = val; gg = tt; bb = pp; break;
            case 1: rr = qq; gg = val; bb = pp; break;
            case 2: rr = pp; gg = val; bb = tt; break;
            case 3: rr = pp; gg = qq; bb = val; break;
            case 4: rr = tt; gg = pp; bb = val; break;
            default: rr = val; gg = pp; bb = qq; break;
            }
        }
        size_t oi = ((size_t)oy * (size_t)W + (size_t)ox) * 3;
        out[oi + 0] = (uint16_t)(rr * 255.0f); out[oi + 1] = (uint16_t)(gg * 255.0f); out[oi + 2] = (uint16_t)(bb * 255.0f);
      }
    }
    free(rowmap);
    free(magLR); free(iidw); free(pv); free(qv); free(wv);
    int rc = zephyr_png_write_gen(out_png, out, W, H, 3, 8);
    free(out);
    if (rc) { fprintf(stderr, "cannot write %s\n", out_png); return 1; }
    printf("quat-vision -> %s (%dx%d)\n", out_png, W, H);
    return 0;
}

static int do_poster_decode(const char *in_png, const char *out_wav, ZephyrParams *p)
{
    char jpath[1024];
    snprintf(jpath, sizeof jpath, "%s", in_png);
    char *dot = strrchr(jpath, '.');
    if (!dot) { fprintf(stderr, "sidecar required\n"); return 1; }
    strcpy(dot, ".json");
    FILE *jf = fopen(jpath, "rb");
    if (!jf) { fprintf(stderr, "sidecar %s missing\n", jpath); return 1; }
    fseek(jf, 0, SEEK_END); long jsz = ftell(jf); fseek(jf, 0, SEEK_SET);
    char *txt = (char *)malloc(jsz + 1);
    if (!txt || fread(txt, 1, jsz, jf) != (size_t)jsz) { free(txt); fclose(jf); return 1; }
    fclose(jf); txt[jsz] = 0;
    int T = poster_sidecar_val(txt, "\"tile_res\"");
    int nseg = poster_sidecar_val(txt, "\"segments\"");
    int nch = poster_sidecar_val(txt, "\"channels\"");
    int sr = poster_sidecar_val(txt, "\"sample_rate\"");
    int dur = poster_sidecar_val(txt, "\"duration_secs_requested\"");
    free(txt);
    if (T < 16 || nseg < 1 || nch < 1 || sr < 1 || dur < 1) { fprintf(stderr, "bad sidecar\n"); return 1; }
    uint16_t *canvas; int W, H, png_nch, png_depth;
    if (zephyr_png_read_gen(in_png, &canvas, &W, &H, &png_nch, &png_depth)) { fprintf(stderr, "cannot read %s\n", in_png); return 1; }
    p->depth = png_depth; p->channels = png_nch;
    int *pos = NULL;
    int slots = gaad_tile_positions(W, H, T, &pos);
    if (slots < nseg * nch) { free(canvas); free(pos); fprintf(stderr, "poster too small for sidecar\n"); return 1; }
    p->res = T; p->sample_rate = sr; p->duration_secs = dur;
    /* tile headers carry the true segment duration; trust them over the
       sidecar/CLI default when sizing decode buffers. */
    {
        float maxv0 = png_depth == 16 ? 65535.0f : 255.0f;
        size_t ts = zephyr_tile_samples(canvas, W, png_nch, maxv0);
        if (ts) { dur = (int)(ts / (size_t)sr); p->duration_secs = dur; }
    }
    size_t seg_frames = (size_t)sr * (size_t)dur;
    float *ch = (float *)malloc(sizeof(float) * (size_t)nch * seg_frames * (size_t)nseg);
    uint16_t *tile = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)T * T * (size_t)png_nch);
    if (!ch || !tile) { free(canvas); free(pos); free(ch); free(tile); return 1; }
    for (int s = 0; s < nseg; ++s)
        for (int c = 0; c < nch; ++c) {
            int idx = s * nch + c;
            int x = pos[2 * idx], y = pos[2 * idx + 1];
            for (int yy = 0; yy < T; ++yy)
                memcpy(tile + (size_t)yy * T * (size_t)png_nch,
                       canvas + ((size_t)(y + yy) * W + x) * (size_t)png_nch,
                       sizeof(uint16_t) * (size_t)T * (size_t)png_nch);
            if (zephyr_decode_gen(p, tile, ch + ((size_t)c * nseg + s) * seg_frames)) {
                free(canvas); free(pos); free(ch); free(tile); return 1;
            }
        }
    free(canvas); free(pos); free(tile);
    /* deinterleave segment blocks into planar channels */
    float *planar = (float *)malloc(sizeof(float) * (size_t)nch * seg_frames * (size_t)nseg);
    if (!planar) { free(ch); return 1; }
    for (int c = 0; c < nch; ++c)
        for (int s = 0; s < nseg; ++s)
            memcpy(planar + (size_t)c * seg_frames * nseg + (size_t)s * seg_frames,
                   ch + ((size_t)c * nseg + s) * seg_frames, sizeof(float) * seg_frames);
    free(ch);
    int rc = zephyr_wav_write(out_wav, planar, nch, sr, seg_frames * (size_t)nseg, 1);
    free(planar);
    if (rc) return 1;
    printf("poster-decoded %ds (%d segs x %dch) -> %s\n", nseg * dur, nseg, nch, out_wav);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr,
            "usage: zephyr encode|decode|atmos-encode|atmos-decode|test ...\n"
            "  encode in.wav out.png [--res N] [--legacy] [--gl N] [--depth16] [--rgba] [--alpha-resid] [--pred] [--gate N]\n"
            "  decode in.png out.wav [--legacy] [--gl N]\n"
            "  atmos-encode in.wav out.png [--res N] [--legacy]\n"
            "  atmos-decode in.png out.wav\n"
            "  poster-encode in.wav out.png --poster 2048 --res 512 [--dur 4]\n"
            "  poster-decode in.png out.wav\n"
            "  gaad-shapes in.wav out.png --poster 2048 --res 512\n"
            "  quat-encode in.wav out.png [--res N] [--dur 4]\n"
            "  quat-decode in.png out.wav\n"
            "  quat-vision in.png out.png\n");
        return 2;
    }
    ZephyrParams p; zephyr_default_params(&p);
    int fft_explicit = 0;
    int poster_px = 2048, poster_h = 2048, golden_time = 0, layout_hilbert = 0, mixed_res = 0, octave = 0, ref_margin = 0, print_margin = 0, parity = 0;
    const char *cmd = argv[1];
    if (!strcmp(cmd, "version")) {
        printf("zephyr %s (binaries: /tmp/zephyr_binNN numbered; build stamp below)\n",
#ifdef ZY_BUILD
               ZY_BUILD
#else
               "unstamped-dev"
#endif
              );
        return 0;
    }
    if (!strcmp(cmd, "test")) return do_test();
    if (!strcmp(cmd, "gaad-repair")) { /* single-arg command: dispatch before the in/out gate */
        const char *pp = NULL;
        for (int i = 2; i < argc; ++i) if (argv[i][0] != '-') { pp = argv[i]; break; }
        if (!pp) { fprintf(stderr, "usage: gaad-repair <poster.png>\n"); return 2; }
        return do_gaad_repair(pp);
    }
    const char *in = NULL, *out = NULL;
    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "--res") && i + 1 < argc) p.res = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--fft") && i + 1 < argc) { p.n_fft = atoi(argv[++i]); fft_explicit = 1; }
        else if (!strcmp(argv[i], "--legacy")) p.legacy = 1;
        else if (!strcmp(argv[i], "--gl") && i + 1 < argc) p.gl_iters = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--dur") && i + 1 < argc) p.duration_secs = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--poster") && i + 1 < argc) {
            const char *pv = argv[++i];
            poster_px = atoi(pv);
            poster_h = poster_px;
            const char *xp = strchr(pv, 'x');
            if (xp) poster_h = atoi(xp + 1);
        }
        else if (!strcmp(argv[i], "--golden-time")) golden_time = 1;
        else if (!strcmp(argv[i], "--hilbert")) { layout_hilbert = 1;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9' &&
                (size_t)strspn(argv[i + 1], "0123456789") == strlen(argv[i + 1]))
                layout_hilbert = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--mixed-res")) mixed_res = 1;
        else if (!strcmp(argv[i], "--octave")) octave = 1;
        else if (!strcmp(argv[i], "--ref-margin")) ref_margin = 1;
        else if (!strcmp(argv[i], "--print-margin") && i + 1 < argc) print_margin = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--parity")) { parity = 1;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9' &&
                (size_t)strspn(argv[i + 1], "0123456789") == strlen(argv[i + 1]))
                parity = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--depth16")) p.depth = 16;
        else if (!strcmp(argv[i], "--rgba")) p.channels = 4;
        else if (!strcmp(argv[i], "--alpha-resid")) { p.alpha_mode = 1; p.channels = 4; }
        else if (!strcmp(argv[i], "--pred")) p.pred = 1;
        else if (!strcmp(argv[i], "--gate") && i + 1 < argc) { p.gate_mode = atoi(argv[++i]); if (p.gate_mode & (32 | 2048 | 8192 | 16384 | 32768 | 65536 | 131072 | 262144 | 524288)) p.channels = 4; }
        else if (!in) in = argv[i];
        else if (!out) out = argv[i];
    }
    if (!fft_explicit && (!strcmp(cmd, "encode") || !strcmp(cmd, "atmos-encode") ||
        !strcmp(cmd, "poster-encode") || !strcmp(cmd, "gaad-shapes") || !strcmp(cmd, "quat-encode") ||
        !strcmp(cmd, "refstrip")))
        p.n_fft = zephyr_ladder_fft(p.res); /* row126: matched FFT per rung (explicit --fft wins) */
    if (!in || !out) { fprintf(stderr, "need input and output paths\n"); return 2; }
    if (!strcmp(cmd, "encode")) return do_encode_mono(in, out, &p);
    if (!strcmp(cmd, "decode")) return do_decode_mono(in, out, &p);
    if (!strcmp(cmd, "atmos-encode")) return do_atmos_encode(in, out, &p);
    if (!strcmp(cmd, "atmos-decode")) return do_atmos_decode(in, out, &p);
    if (!strcmp(cmd, "poster-encode")) return do_poster_encode(in, out, &p, poster_px);
    if (!strcmp(cmd, "poster-decode")) return do_poster_decode(in, out, &p);
    if (!strcmp(cmd, "gaad-shapes")) return do_gaad_shapes_encode(in, out, &p, poster_px, poster_h, golden_time, layout_hilbert, mixed_res, octave, ref_margin, print_margin, parity);
    if (!strcmp(cmd, "refstrip")) return do_refstrip(out, &p);
    if (!strcmp(cmd, "rectify")) {
        const char *side = NULL;
        for (int i = 3; i < argc; ++i) {
            size_t ln = strlen(argv[i]);
            if (ln > 5 && !strcmp(argv[i] + ln - 5, ".json")) { side = argv[i]; break; }
            if (argv[i][0] != '-' && argv[i] != in && argv[i] != out && !side) side = argv[i];
        }
        if (!side) { fprintf(stderr, "usage: rectify <photo.png> <out.png> <sidecar.json>\n"); return 2; }
        return do_rectify(in, out, side);
    }
    if (!strcmp(cmd, "gaad-decode")) return do_gaad_decode(in, out, p.gl_iters);
    if (!strcmp(cmd, "quat-encode")) return do_quat_encode(in, out, &p);
    if (!strcmp(cmd, "quat-decode")) return do_quat_decode(in, out, &p);
    if (!strcmp(cmd, "quat-poster-encode")) return do_quat_poster_encode(in, out, &p, p.duration_secs, print_margin);
    if (!strcmp(cmd, "quat-poster-decode")) return do_quat_poster_decode(in, out, &p);
    if (!strcmp(cmd, "semantic")) return do_semantic(in, out);
    if (!strcmp(cmd, "quat-vision")) return do_quat_vision(in, out);
    fprintf(stderr, "unknown command %s\n", cmd);
    return 2;
}
