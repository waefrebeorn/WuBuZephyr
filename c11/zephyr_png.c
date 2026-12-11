/*
 * zephyr_png.c -- minimal PNG RGB8 writer/reader with its own inflate.
 * Writer: stored DEFLATE blocks (valid zlib/PNG, larger than compressed).
 * Reader: full inflate (stored/fixed/dynamic Huffman) + unfilter 0..4.
 * Only color type 2 (truecolor RGB, 8-bit) and grayscale (0) are read.
 */
#include "zephyr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- CRC32 / Adler32 ---------------- */

static uint32_t crc_table[256];
static int crc_table_built = 0;

static void crc_build(void)
{
    for (uint32_t n = 0; n < 256; ++n) {
        uint32_t c = n;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        crc_table[n] = c;
    }
    crc_table_built = 1;
}

static uint32_t crc_update(uint32_t crc, const unsigned char *buf, size_t len)
{
    if (!crc_table_built) crc_build();
    crc = ~crc;
    /* caller passes either running (pre-inverted) -- we use the raw form:
       start crc=0xFFFFFFFF semantics via ~ at entry/exit convention below */
    for (size_t i = 0; i < len; ++i) crc = crc_table[(crc ^ buf[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}


/* ---------------- writer ---------------- */

typedef struct { unsigned char *buf; size_t len, cap; } Grow;

static int grow_put(Grow *g, const void *data, size_t n)
{
    if (g->len + n > g->cap) {
        size_t nc = g->cap ? g->cap : 4096;
        while (nc < g->len + n) nc *= 2;
        unsigned char *nb = (unsigned char *)realloc(g->buf, nc);
        if (!nb) return -1;
        g->buf = nb; g->cap = nc;
    }
    memcpy(g->buf + g->len, data, n);
    g->len += n;
    return 0;
}

static int grow_u32be(Grow *g, uint32_t v)
{
    unsigned char b[4] = {(unsigned char)(v >> 24), (unsigned char)(v >> 16),
                          (unsigned char)(v >> 8), (unsigned char)v};
    return grow_put(g, b, 4);
}

static int png_chunk(Grow *g, const char type[4], const unsigned char *data, size_t n)
{
    if (grow_u32be(g, (uint32_t)n)) return -1;
    size_t crc_start = g->len;
    if (grow_put(g, type, 4)) return -1;
    if (n && grow_put(g, data, n)) return -1;
    uint32_t crc = crc_update(0, g->buf + crc_start, 4 + n);
    return grow_u32be(g, crc);
}

/* ---- row148: DEFLATE compressor (LZ77 hash chains + fixed Huffman) ---- */
typedef struct { uint32_t bitbuf; int bitcnt; Grow *g; int err; } BitW;
static void bw_put(BitW *b, uint32_t val, int nbits) {
    if (b->err) return;
    b->bitbuf |= val << b->bitcnt;
    b->bitcnt += nbits;
    while (b->bitcnt >= 8) {
        unsigned char c = (unsigned char)(b->bitbuf & 0xFF);
        if (grow_put(b->g, &c, 1)) { b->err = 1; return; }
        b->bitbuf >>= 8; b->bitcnt -= 8;
    }
}
static void bw_flush(BitW *b) {
    if (b->bitcnt > 0 && !b->err) {
        unsigned char c = (unsigned char)(b->bitbuf & 0xFF);
        if (grow_put(b->g, &c, 1)) b->err = 1;
        b->bitbuf = 0; b->bitcnt = 0;
    }
}
static uint32_t revbits(uint32_t v, int n) {
    uint32_t r = 0;
    for (int i = 0; i < n; ++i) { r = (r << 1) | (v & 1); v >>= 1; }
    return r;
}
/* fixed Huffman codes: literals 0-143:8, 144-255:9, 256-279:7, 280-287:8; dist: 5 bits all */
static void bw_lit(BitW *b, int sym) {
    int code, len;
    if (sym < 144) { code = 0x30 + sym; len = 8; }
    else if (sym < 256) { code = 0x190 + (sym - 144); len = 9; }
    else if (sym < 280) { code = sym - 256; len = 7; }
    else { code = 0xC0 + (sym - 280); len = 8; }
    bw_put(b, revbits((uint32_t)code, len), len);
}
static const int zy_len_base[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
static const int zy_len_extra[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
static const int zy_dist_base[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
static const int zy_dist_extra[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
#define ZY_HASH_BITS 15
#define ZY_HASH_SIZE (1 << ZY_HASH_BITS)
static uint32_t zy_hash3(const unsigned char *p) {
    uint32_t v = ((uint32_t)p[0] << 10) ^ ((uint32_t)p[1] << 5) ^ (uint32_t)p[2];
    return ((v * 2654435761u) >> (32 - ZY_HASH_BITS)) & (ZY_HASH_SIZE - 1);
}
/* appends a single final fixed-Huffman DEFLATE block to z (which already
 * holds the zlib header). Stored-block fallback if compressed is bigger.
 * Returns 0 ok, -1 fail. `z` here is the Grow holding zlib header+IDAT. */
static int zy_deflate_fixed(const unsigned char *in, size_t n, Grow *z) {
    /* try compressed path into temp Grow */
    Grow tmp; memset(&tmp, 0, sizeof tmp);
    BitW bw; bw.bitbuf = 0; bw.bitcnt = 0; bw.g = &tmp; bw.err = 0;
    bw_put(&bw, 1, 1); bw_put(&bw, 1, 2); /* BFINAL=1, BTYPE=01 fixed */
    int *head = malloc(sizeof(int) * ZY_HASH_SIZE);
    int *prev = malloc(sizeof(int) * (n ? n : 1));
    if (!head || !prev) { free(head); free(prev); free(tmp.buf); return -1; }
    for (int i = 0; i < ZY_HASH_SIZE; ++i) head[i] = -1;
    size_t i = 0;
    while (i < n) {
        int bestlen = 0, bestdist = 0;
        if (i + 2 < n) {
            uint32_t h = zy_hash3(in + i);
            int cand = head[h];
            int tries = 0;
            while (cand >= 0 && (size_t)(i - (size_t)cand) <= 32768 && tries < 32) {
                size_t maxl = n - i; if (maxl > 258) maxl = 258;
                size_t l = 0;
                while (l < maxl && in[(size_t)cand + l] == in[i + l]) l++;
                if ((int)l > bestlen) { bestlen = (int)l; bestdist = (int)(i - (size_t)cand); if (l >= 258) break; }
                cand = prev[cand]; tries++;
            }
        }
        if (bestlen >= 3) {
            int li = 0;
            while (li < 28 && !(bestlen >= zy_len_base[li] && bestlen < zy_len_base[li + 1])) li++;
            if (bestlen == 258) li = 28;
            bw_lit(&bw, 257 + li);
            if (zy_len_extra[li]) bw_put(&bw, (uint32_t)(bestlen - zy_len_base[li]), zy_len_extra[li]);
            int di = 0;
            while (di < 29 && !(bestdist >= zy_dist_base[di] && bestdist < zy_dist_base[di + 1])) di++;
            bw_put(&bw, revbits((uint32_t)di, 5), 5);
            if (zy_dist_extra[di]) bw_put(&bw, (uint32_t)(bestdist - zy_dist_base[di]), zy_dist_extra[di]);
            for (int k = 0; k < bestlen; ++k) {
                if (i + 2 < n) { uint32_t h = zy_hash3(in + i); prev[i] = head[h]; head[h] = (int)i; }
                else prev[i] = -1;
                i++;
            }
        } else {
            bw_lit(&bw, in[i]);
            if (i + 2 < n) { uint32_t h = zy_hash3(in + i); prev[i] = head[h]; head[h] = (int)i; }
            else prev[i] = -1;
            i++;
        }
        if (bw.err) { free(head); free(prev); free(tmp.buf); return -1; }
    }
    bw_lit(&bw, 256);
    bw_flush(&bw);
    free(head); free(prev);
    if (bw.err) { free(tmp.buf); return -1; }
    /* stored size would be n + 5*ceil(n/65535) + zlib-hdr already present;
       compressed wins if tmp.len <= that */
    size_t stored_est = n + 5 * ((n + 65534) / 65535) + 2;
    if (tmp.len + 2 <= stored_est) {
        int rc = grow_put(z, tmp.buf, tmp.len);
        free(tmp.buf);
        return rc ? -1 : 0;
    }
    free(tmp.buf);
    /* stored fallback */
    size_t pos = 0;
    while (pos < n) {
        size_t chunk = n - pos; if (chunk > 65535) chunk = 65535;
        int last = (pos + chunk == n);
        unsigned char hdr[5];
        hdr[0] = last ? 1 : 0;
        hdr[1] = (unsigned char)(chunk & 0xFF);
        hdr[2] = (unsigned char)((chunk >> 8) & 0xFF);
        hdr[3] = (unsigned char)(~chunk & 0xFF);
        hdr[4] = (unsigned char)((~chunk >> 8) & 0xFF);
        if (grow_put(z, hdr, 5) || grow_put(z, in + pos, chunk)) return -1;
        pos += chunk;
    }
    if (n == 0) {
        unsigned char hdr[5] = {1, 0, 0, 0xFF, 0xFF};
        if (grow_put(z, hdr, 5)) return -1;
    }
    return 0;
}

/* Generalized writer: samples are uint16 values quantized at `depth`
 * (8 or 16), nch in {1,3,4} (gray/RGB/RGBA). Row148: DEFLATE via LZ77
 * hash chains + fixed Huffman (stored fallback when not smaller).
 * Per-row filter choice by MSAD heuristic (libpng-style). */
int zephyr_png_write_gen(const char *path, const uint16_t *px, int w, int h, int nch, int depth)
{
    Grow g; memset(&g, 0, sizeof g);
    static const unsigned char sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    int sbytes = (depth == 16) ? 2 : 1;
    if (grow_put(&g, sig, 8)) goto fail;
    {
        unsigned char ihdr[13];
        ihdr[0] = (unsigned char)(w >> 24); ihdr[1] = (unsigned char)(w >> 16);
        ihdr[2] = (unsigned char)(w >> 8);  ihdr[3] = (unsigned char)w;
        ihdr[4] = (unsigned char)(h >> 24); ihdr[5] = (unsigned char)(h >> 16);
        ihdr[6] = (unsigned char)(h >> 8);  ihdr[7] = (unsigned char)h;
        ihdr[8] = (unsigned char)depth;
        ihdr[9] = (unsigned char)(nch == 1 ? 0 : nch == 3 ? 2 : 6);
        ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
        if (png_chunk(&g, "IHDR", ihdr, 13)) goto fail;
    }
    {
        size_t rowbytes = (size_t)w * (size_t)nch * (size_t)sbytes;
        size_t rowlen = rowbytes + 1;
        Grow z; memset(&z, 0, sizeof z);
        unsigned char zh[2] = {0x78, 0x01};
        if (grow_put(&z, zh, 2)) { free(z.buf); goto fail; }
        /* build full filtered scanline stream first (Adler32 over it) */
        Grow rawg; memset(&rawg, 0, sizeof rawg);
        unsigned char *scan = (unsigned char *)malloc(rowlen);
        unsigned char *prevrow = (unsigned char *)calloc(rowbytes + 1, 1);
        unsigned char *currow = (unsigned char *)malloc(rowbytes + 1);
        if (!scan || !currow || !prevrow) { free(scan); free(currow); free(prevrow); free(z.buf); goto fail; }
        uint32_t ad_a = 1, ad_b = 0;
        int fail = 0;
        size_t bpp = (size_t)nch * (size_t)sbytes;
        for (int yy = 0; yy < h && !fail; ++yy) {
            const uint16_t *src = px + (size_t)yy * (size_t)w * (size_t)nch;
            if (sbytes == 2) {
                for (size_t i = 0; i < (size_t)w * (size_t)nch; ++i) {
                    currow[1 + 2 * i] = (unsigned char)(src[i] >> 8);
                    currow[1 + 2 * i + 1] = (unsigned char)(src[i] & 0xFF);
                }
            } else {
                for (size_t i = 0; i < (size_t)w * (size_t)nch; ++i)
                    currow[1 + i] = (unsigned char)(src[i] & 0xFF);
            }
            /* MSAD filter choice among {None, Sub, Up, Paeth} */
            int bestf = 0; long bestscore = -1;
            static unsigned char fbuf[4][8192 * 4];
            /* fallthrough-safe: use heap if row too wide for fbuf */
            unsigned char *fb[4]; int fbheap = 0;
            if (rowbytes <= sizeof(fbuf[0])) { for (int f = 0; f < 4; ++f) fb[f] = fbuf[f]; }
            else { fbheap = 1; for (int f = 0; f < 4; ++f) { fb[f] = malloc(rowbytes); if (!fb[f]) { fail = 1; break; } } if (fail) { for (int f = 0; f < 4; ++f) free(fb[f]); break; } }
            for (int f = 0; f < 4; ++f) {
                long score = 0;
                for (size_t i = 0; i < rowbytes; ++i) {
                    int a = i >= bpp ? currow[1 + i - bpp] : 0;
                    int b = yy > 0 ? prevrow[1 + i] : 0;
                    int c = (i >= bpp && yy > 0) ? prevrow[1 + i - bpp] : 0;
                    int v = currow[1 + i], pred;
                    switch (f) {
                        case 0: pred = 0; break;
                        case 1: pred = a; break;
                        case 2: pred = b; break;
                        default: { int pp = a + b - c, pa = abs(pp - a), pb = abs(pp - b), pc2 = abs(pp - c); pred = (pa <= pb && pa <= pc2) ? a : (pb <= pc2 ? b : c); }
                    }
                    int fv = (v - pred) & 0xFF;
                    fb[f][i] = (unsigned char)fv;
                    score += fv < 128 ? fv : 256 - fv;
                }
                if (bestscore < 0 || score < bestscore) { bestscore = score; bestf = f; }
            }
            scan[0] = (unsigned char)(bestf == 3 ? 4 : bestf);
            memcpy(scan + 1, fb[bestf], rowbytes);
            if (fbheap) for (int f = 0; f < 4; ++f) free(fb[f]);
            for (size_t i = 0; i < rowlen; ++i) {
                ad_a = (ad_a + scan[i]) % 65521u; ad_b = (ad_b + ad_a) % 65521u;
            }
            if (grow_put(&rawg, scan, rowlen)) fail = 1;
            memcpy(prevrow, currow, rowbytes + 1);
        }
        free(scan); free(currow); free(prevrow);
        if (fail) { free(rawg.buf); free(z.buf); goto fail; }
        /* DEFLATE(x) LZ77 fixed-Huffman; fall back to stored if bigger */
        if (zy_deflate_fixed(rawg.buf, rawg.len, &z)) { free(rawg.buf); free(z.buf); goto fail; }
        free(rawg.buf);
        {
            unsigned char ab[4] = {(unsigned char)(ad_b >> 8), (unsigned char)ad_b,
                                   (unsigned char)(ad_a >> 8), (unsigned char)ad_a};
            if (grow_put(&z, ab, 4)) { free(z.buf); goto fail; }
        }
        if (png_chunk(&g, "IDAT", z.buf, z.len)) { free(z.buf); goto fail; }
        free(z.buf);
    }
    if (png_chunk(&g, "IEND", NULL, 0)) goto fail;
    {
        FILE *f = fopen(path, "wb");
        if (!f) goto fail;
        size_t wr = fwrite(g.buf, 1, g.len, f);
        int fc = fclose(f);
        free(g.buf);
        /* fclose flushes stdio buffers: a full disk can pass fwrite yet
           fail here (row110) -- check both or PNGs corrupt silently */
        return (wr == g.len && fc == 0) ? 0 : -1;
    }
fail:
    free(g.buf);
    return -1;
}

int zephyr_png_write(const char *path, const uint8_t *rgb, int w, int h)
{
    uint16_t *tmp = (uint16_t *)malloc((size_t)w * (size_t)h * 3 * sizeof(uint16_t));
    if (!tmp) return -1;
    for (size_t i = 0; i < (size_t)w * (size_t)h * 3; ++i) tmp[i] = rgb[i];
    int rc = zephyr_png_write_gen(path, tmp, w, h, 3, 8);
    free(tmp);
    return rc;
}

/* ---------------- inflate ---------------- */

typedef struct {
    const unsigned char *data;
    size_t len, pos;
    uint32_t bitbuf;
    int bitcnt;
} BitReader;

static int br_bits(BitReader *br, int need, uint32_t *out)
{
    while (br->bitcnt < need) {
        if (br->pos >= br->len) return -1;
        br->bitbuf |= (uint32_t)br->data[br->pos++] << br->bitcnt;
        br->bitcnt += 8;
    }
    *out = br->bitbuf & ((need >= 32) ? 0xFFFFFFFFu : ((1u << need) - 1u));
    br->bitbuf >>= need;
    br->bitcnt -= need;
    return 0;
}

typedef struct {
    uint16_t counts[16];
    uint16_t symbols[288 + 32];
    int nsym;
} Huff;

static int huff_build(Huff *h, const uint8_t *lengths, int n)
{
    memset(h, 0, sizeof *h);
    for (int i = 0; i < n; ++i) {
        if (lengths[i] > 15) return -1;
        h->counts[lengths[i]]++;
    }
    if (h->counts[0] == n) return -1;
    int offs[16] = {0};
    offs[1] = 0; /* canonical: len-1 symbols first (counts[0] excluded) */
    for (int i = 2; i < 16; ++i) offs[i] = offs[i - 1] + h->counts[i - 1];
    for (int i = 0; i < n; ++i)
        if (lengths[i]) h->symbols[offs[lengths[i]]++] = (uint16_t)i;
    h->nsym = offs[15] + h->counts[15];
    return 0;
}

static int huff_decode(BitReader *br, const Huff *h)
{
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; ++len) {
        uint32_t bit;
        if (br_bits(br, 1, &bit)) return -1;
        code |= (int)bit;
        int count = h->counts[len];
        if (code - first < count) return h->symbols[index + (code - first)];
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}

static const int LEN_BASE[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const int LEN_EXT[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const int DIST_BASE[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const int DIST_EXT[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static int inflate_block(BitReader *br, Grow *out, const Huff *lit, const Huff *dst)
{
    for (;;) {
        int sym = huff_decode(br, lit);
        if (sym < 0) { return -1; }
        if (sym < 256) {
            unsigned char c = (unsigned char)sym;
            if (grow_put(out, &c, 1)) return -1;
        } else if (sym == 256) {
            return 0;
        } else {
            int li = sym - 257;
            if (li >= 29) return -1;
            uint32_t ext = 0;
            if (LEN_EXT[li] && br_bits(br, LEN_EXT[li], &ext)) return -1;
            int len = LEN_BASE[li] + (int)ext;
            int dsym = huff_decode(br, dst);
            if (dsym < 0 || dsym >= 30) { return -1; }
            uint32_t dext = 0;
            if (DIST_EXT[dsym] && br_bits(br, DIST_EXT[dsym], &dext)) return -1;
            int dist = DIST_BASE[dsym] + (int)dext;
            if ((size_t)dist > out->len) { return -1; }
            for (int i = 0; i < len; ++i) {
                unsigned char c = out->buf[out->len - dist];
                if (grow_put(out, &c, 1)) return -1;
            }
        }
    }
}

static int inflate_data(const unsigned char *data, size_t len, Grow *out)
{
    if (len < 2) return -1;
    BitReader br; memset(&br, 0, sizeof br);
    br.data = data + 2; br.len = len - 2; /* skip zlib header (Adler at end ignored by stream) */
    static const int clorder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    for (;;) {
        uint32_t last, type;
        if (br_bits(&br, 1, &last)) return -1;
        if (br_bits(&br, 2, &type)) return -1;
        if (type == 0) {
            /* stored: align to byte */
            br.bitcnt = 0; br.bitbuf = 0;
            if (br.pos + 4 > br.len) return -1;
            int n = br.data[br.pos] | (br.data[br.pos + 1] << 8);
            br.pos += 4;
            if (br.pos + (size_t)n > br.len) return -1;
            if (grow_put(out, br.data + br.pos, (size_t)n)) return -1;
            br.pos += (size_t)n;
        } else {
            Huff lit, dst;
            uint8_t lens[288 + 32];
            int dyn_hlit = 288, dyn_hdist = 32; /* fixed-table defaults */
            memset(lens, 0, sizeof lens);
            if (type == 1) {
                for (int i = 0; i < 288; ++i) lens[i] = (uint8_t)(i < 144 ? 8 : (i < 256 ? 9 : (i < 280 ? 7 : 8)));
                for (int i = 0; i < 32; ++i) lens[288 + i] = 5;
            } else if (type == 2) {
                uint32_t hlit, hdist, hclen;
                if (br_bits(&br, 5, &hlit)) return -1;
                if (br_bits(&br, 5, &hdist)) return -1;
                if (br_bits(&br, 4, &hclen)) return -1;
                hlit += 257; hdist += 1; hclen += 4;
                dyn_hlit = (int)hlit; dyn_hdist = (int)hdist;
                if (hlit > 288 || hdist > 32) { return -1; }
                uint8_t clen[19] = {0};
                for (uint32_t i = 0; i < hclen; ++i) {
                    uint32_t v;
                    if (br_bits(&br, 3, &v)) return -1;
                    clen[clorder[i]] = (uint8_t)v;
                }
                Huff ch;
                if (huff_build(&ch, clen, 19)) { return -1; }
                int total = (int)(hlit + hdist);
                int idx = 0;
                while (idx < total) {
                    int sym = huff_decode(&br, &ch);
                    if (sym < 0) { return -1; }
                    if (sym < 16) {
                        lens[idx++] = (uint8_t)sym;
                    } else if (sym == 16) {
                        if (idx == 0) return -1;
                        uint32_t rep;
                        if (br_bits(&br, 2, &rep)) return -1;
                        rep += 3;
                        uint8_t prev = lens[idx - 1];
                        while (rep--) { if (idx >= total) return -1; lens[idx++] = prev; }
                    } else if (sym == 17) {
                        uint32_t rep;
                        if (br_bits(&br, 3, &rep)) return -1;
                        rep += 3;
                        while (rep--) { if (idx >= total) return -1; lens[idx++] = 0; }
                    } else if (sym == 18) {
                        uint32_t rep;
                        if (br_bits(&br, 7, &rep)) return -1;
                        rep += 11;
                        while (rep--) { if (idx >= total) return -1; lens[idx++] = 0; }
                    } else return -1;
                }
            } else return -1;
            if (huff_build(&lit, lens, dyn_hlit)) { return -1; } /* stop at hlit: entries after are dist lens */
            /* dist lengths follow lit lengths at dyn_hlit (NOT fixed 288) */
            if (huff_build(&dst, lens + dyn_hlit, dyn_hdist)) { return -1; }
            if (inflate_block(&br, out, &lit, &dst)) return -1;
        }
        if (last) break;
    }
    return 0;
}

/* ---------------- reader ---------------- */

static uint32_t rd32be(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static int paeth(int a, int b, int c)
{
    int p = a + b - c;
    int pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

int zephyr_png_read_gen(const char *path, uint16_t **px_out, int *w_out, int *h_out,
                        int *nch_out, int *depth_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *raw = (unsigned char *)malloc(sz > 0 ? sz : 1);
    if (!raw) { fclose(f); return -1; }
    if (fread(raw, 1, (size_t)sz, f) != (size_t)sz) { free(raw); fclose(f); return -1; }
    fclose(f);
    static const unsigned char sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (sz < 8 || memcmp(raw, sig, 8)) { free(raw); return -1; }
    int w = 0, h = 0, ctype = -1, bdepth = 0;
    Grow idat; memset(&idat, 0, sizeof idat);
    size_t pos = 8;
    while (pos + 12 <= (size_t)sz) {
        uint32_t clen = rd32be(raw + pos);
        const unsigned char *type = raw + pos + 4;
        if (pos + 12 + clen > (size_t)sz) { free(raw); free(idat.buf); return -1; }
        if (!memcmp(type, "IHDR", 4) && clen >= 13) {
            w = (int)rd32be(raw + pos + 8);
            h = (int)rd32be(raw + pos + 12);
            bdepth = raw[pos + 16];
            ctype = raw[pos + 17];
        } else if (!memcmp(type, "IDAT", 4)) {
            if (grow_put(&idat, raw + pos + 8, clen)) { free(raw); free(idat.buf); return -1; }
        } else if (!memcmp(type, "IEND", 4)) {
            break;
        }
        pos += 12 + clen;
    }
    free(raw);
    if (w <= 0 || h <= 0 || (bdepth != 8 && bdepth != 16) ||
        (ctype != 0 && ctype != 2 && ctype != 6)) { free(idat.buf); return -1; }
    int nch = (ctype == 0) ? 1 : (ctype == 2) ? 3 : 4;
    int sbytes = bdepth / 8;
    int bpp = nch * sbytes;
    Grow pix; memset(&pix, 0, sizeof pix);
    if (inflate_data(idat.buf, idat.len, &pix)) { free(idat.buf); free(pix.buf); return -1; }
    free(idat.buf);
    size_t stride = (size_t)w * (size_t)bpp;
    if (pix.len < (stride + 1) * (size_t)h) { free(pix.buf); return -1; }
    uint16_t *px = (uint16_t *)malloc((size_t)w * (size_t)h * (size_t)nch * sizeof(uint16_t));
    if (!px) { free(pix.buf); return -1; }
    Grow rec; memset(&rec, 0, sizeof rec);
    if (grow_put(&rec, pix.buf, pix.len)) { free(pix.buf); free(px); return -1; }
    for (int yy = 0; yy < h; ++yy) {
        unsigned char *row = rec.buf + (size_t)yy * (stride + 1);
        int filter = row[0];
        unsigned char *dst = row + 1;
        const unsigned char *prev = yy > 0 ? rec.buf + (size_t)(yy - 1) * (stride + 1) + 1 : NULL;
        for (size_t x = 0; x < stride; ++x) {
            int a = x >= (size_t)bpp ? dst[x - bpp] : 0;
            int b = prev ? prev[x] : 0;
            int c = (prev && x >= (size_t)bpp) ? prev[x - bpp] : 0;
            int v = dst[x];
            int recon;
            switch (filter) {
                case 0: recon = v; break;
                case 1: recon = v + a; break;
                case 2: recon = v + b; break;
                case 3: recon = v + (a + b) / 2; break;
                case 4: recon = v + paeth(a, b, c); break;
                default: free(rec.buf); free(pix.buf); free(px); return -1;
            }
            dst[x] = (unsigned char)(recon & 0xFF);
        }
    }
    free(pix.buf);
    for (int yy = 0; yy < h; ++yy) {
        const unsigned char *row = rec.buf + (size_t)yy * (stride + 1) + 1;
        uint16_t *dst = px + (size_t)yy * (size_t)w * (size_t)nch;
        if (sbytes == 2) {
            for (size_t i = 0; i < (size_t)w * (size_t)nch; ++i)
                dst[i] = (uint16_t)((row[2 * i] << 8) | row[2 * i + 1]);
        } else {
            for (size_t i = 0; i < (size_t)w * (size_t)nch; ++i) dst[i] = row[i];
        }
    }
    free(rec.buf);
    *px_out = px; *w_out = w; *h_out = h; *nch_out = nch; *depth_out = bdepth;
    return 0;
}

int zephyr_png_read(const char *path, uint8_t **rgb_out, int *w_out, int *h_out)
{
    uint16_t *px = NULL; int w, h, nch, depth;
    if (zephyr_png_read_gen(path, &px, &w, &h, &nch, &depth)) return -1;
    if (depth != 8 || nch == 4) { free(px); return -1; }
    uint8_t *rgb = (uint8_t *)malloc((size_t)w * (size_t)h * 3);
    if (!rgb) { free(px); return -1; }
    if (nch == 3) {
        for (size_t i = 0; i < (size_t)w * (size_t)h * 3; ++i) rgb[i] = (uint8_t)px[i];
    } else {
        for (size_t i = 0; i < (size_t)w * (size_t)h; ++i) {
            rgb[3 * i] = rgb[3 * i + 1] = rgb[3 * i + 2] = (uint8_t)px[i];
        }
    }
    free(px);
    *rgb_out = rgb; *w_out = w; *h_out = h;
    return 0;
}
