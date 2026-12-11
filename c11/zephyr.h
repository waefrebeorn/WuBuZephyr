/*
 * zephyr.h -- Zephyr-HD audio<->image codec, pure C11 slerm + v2 improvements.
 *
 * Original Python codec: waefrebeorn/wubuwizard wubumind_codec.py (commit
 * c186d22, 2 Oct 2025). This is a from-scratch C11 reimplementation in the
 * WuBuMath tradition: only libc + libm, no FFT/PNG libraries.
 *
 * Image layout (mono tile, square `res` x `res`, RGB8):
 *   R = log magnitude of STFT, 140 dB span mapped to [0,255]
 *   G = sin(phase), B = cos(phase), each mapped [-1,1] -> [0,255]
 *   5 harmonic bands (crossovers 300 / 4000 / 10000 / 16000 Hz) stacked
 *   vertically, 1 chroma bar at the bottom, side bars left (mean spectrum
 *   profile) and right (original peak, uniform -- decoder reads mean).
 *
 * v2 improvements over the Python original (legacy mode reproduces it):
 *   1. Band pixel heights proportional to STFT bin counts (was: fixed bar
 *      heights -- bass bins were upscaled ~15x, harmonics downscaled ~3x,
 *      destroying harmonic detail). Resize is now ~1:1 per band.
 *   2. Full 140 dB magnitude range used (was: librosa amplitude_to_db
 *      top_db=80 clamp mapped into a 140 span, wasting the bottom half
 *      of the R channel).
 *   3. Griffin-Lim polish option on decode (stored phase as init; a few
 *      iterations restore STFT consistency after resize damage).
 *
 * Fidelity is NOT bit-exact: the bin<->row resize is the deliberate lossy
 * step (PNG storage itself is lossless). Round-trip SNR grows with res.
 */
#ifndef WUBU_ZEPHYR_H
#define WUBU_ZEPHYR_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int sample_rate;     /* 48000 */
    int duration_secs;   /* 4 */
    int res;             /* tile edge, square (512/1024/2048...) */
    int n_fft;           /* 2048 */
    int legacy;          /* 1 = original row allocation + 80 dB clamp */
    int gl_iters;        /* decoder Griffin-Lim polish iterations (0 = off) */
    int depth;           /* 8 or 16 bits per sample in the stored PNG */
    int channels;        /* 3 (RGB) or 4 (RGBA; alpha = mag-residual in v2) */
    int pred;            /* 1 = predictive-phase packing (residual phasor) */
    int alpha_mode;      /* 1 = alpha carries magnitude quantization residual */
    int gate_mode;       /* 0 = pure phasor G/B; 2 = magnitude-gated (black floor) */
} ZephyrParams;

/* defaults: 48 kHz, 4 s, res 1024, n_fft 2048, v2 */
void zephyr_default_params(ZephyrParams *p);

/* Encode mono float samples (any length; trimmed/padded to duration*sr)
 * into an RGB8 tile res*res*3. Returns 0 on success. */
int zephyr_encode(const ZephyrParams *p, const float *samples, size_t n,
                  uint8_t *rgb_out);

/* Decode an RGB8 tile back to mono float samples (duration*sr floats).
 * Returns 0 on success. */
int zephyr_decode(const ZephyrParams *p, const uint8_t *rgb, float *samples_out);

/* Generalized codec: pixel buffer holds `channels` samples per pixel
 * quantized at `depth` bits (values 0..255 or 0..65535). Legacy mode
 * forces depth=8/channels=3/gate=0. Buffer size = res*res*channels uint16. */
int zephyr_encode_gen(const ZephyrParams *p, const float *samples, size_t n,
                      uint16_t *out);
int zephyr_decode_gen(const ZephyrParams *p, const uint16_t *px, float *samples_out);
size_t zephyr_tile_samples(const uint16_t *rgb, int w, int nch, float maxv);
int zephyr_tile_sr(const uint16_t *rgb, int w, int nch, float maxv);
int zephyr_sr_index(int sr); /* standard-rate table index or -1 (header v4) */
int zephyr_encode_quat(const ZephyrParams *p, const float *chL, const float *chR,
                       size_t n, uint16_t *out_rgba16, int *W, int *H);
int zephyr_decode_quat(const ZephyrParams *p, const uint16_t *rgba16, int W, int H,
                       float *outL, float *outR, size_t n);

/* PNG (RGB8, color type 2): writer uses stored DEFLATE blocks (valid PNG,
 * no zlib dependency); reader implements full inflate (stored/fixed/
 * dynamic) so ordinary compressed PNGs also decode. */
int zephyr_png_write(const char *path, const uint8_t *rgb, int w, int h);
int zephyr_png_read(const char *path, uint8_t **rgb_out, int *w_out, int *h_out);
/* Generalized PNG IO: uint16 samples at depth 8/16, nch 1/3/4. */
int zephyr_png_write_gen(const char *path, const uint16_t *px, int w, int h, int nch, int depth);
int zephyr_png_read_gen(const char *path, uint16_t **px_out, int *w_out, int *h_out,
                        int *nch_out, int *depth_out);

/* WAV IO: PCM16 and float32, multichannel. */
int zephyr_wav_read(const char *path, float **ch_out, int *nch_out,
                    int *sr_out, size_t *frames_out);
int zephyr_wav_write(const char *path, const float *ch, int nch, int sr,
                     size_t frames, int float_fmt);

#endif /* WUBU_ZEPHYR_H */
