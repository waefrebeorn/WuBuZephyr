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

int zephyr_png_write(const char *path, const uint8_t *rgb, int w, int h)
{
    Grow g; memset(&g, 0, sizeof g);
    static const unsigned char sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (grow_put(&g, sig, 8)) goto fail;
    {
        unsigned char ihdr[13];
        ihdr[0] = (unsigned char)(w >> 24); ihdr[1] = (unsigned char)(w >> 16);
        ihdr[2] = (unsigned char)(w >> 8);  ihdr[3] = (unsigned char)w;
        ihdr[4] = (unsigned char)(h >> 24); ihdr[5] = (unsigned char)(h >> 16);
        ihdr[6] = (unsigned char)(h >> 8);  ihdr[7] = (unsigned char)h;
        ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
        if (png_chunk(&g, "IHDR", ihdr, 13)) goto fail;
    }
    {
        /* raw scanlines with filter byte 0, wrapped in stored DEFLATE */
        size_t row = (size_t)w * 3 + 1;
        size_t total = row * (size_t)h;
        Grow z; memset(&z, 0, sizeof z);
        unsigned char zh[2] = {0x78, 0x01};
        if (grow_put(&z, zh, 2)) { free(z.buf); goto fail; }
        size_t done = 0;
        unsigned char *scan = (unsigned char *)malloc(row);
        if (!scan) { free(z.buf); goto fail; }
        uint32_t adler_a = 1, adler_b = 0;
        while (done < total) {
            size_t blk = total - done; if (blk > 65535) blk = 65535;
            int last = (done + blk == total);
            unsigned char hdr[5];
            hdr[0] = last ? 1 : 0;
            hdr[1] = (unsigned char)(blk & 0xFF);
            hdr[2] = (unsigned char)((blk >> 8) & 0xFF);
            hdr[3] = (unsigned char)(~blk & 0xFF);
            hdr[4] = (unsigned char)((~blk >> 8) & 0xFF);
            if (grow_put(&z, hdr, 5)) { free(scan); free(z.buf); goto fail; }
            size_t put = 0;
            while (put < blk) {
                size_t r = done / row, off = done % row;
                size_t nrow = row - off; if (nrow > blk - put) nrow = blk - put;
                if (off == 0) scan[0] = 0;
                memcpy(scan + (off == 0 ? 1 : off), rgb + (size_t)r * w * 3 + (off ? off - 1 : 0), nrow - (off == 0 ? 1 : 0));
                /* adler over the literal bytes placed */
                const unsigned char *p = scan + (off == 0 ? 1 : off);
                size_t pn = nrow - (off == 0 ? 1 : 0);
                for (size_t i = 0; i < pn; ++i) { adler_a = (adler_a + p[i]) % 65521u; adler_b = (adler_b + adler_a) % 65521u; }
                if (off == 0) { adler_a = (adler_a + 0) % 65521u; adler_b = (adler_b + adler_a) % 65521u; }
                if (grow_put(&z, off == 0 ? scan : scan + off, nrow)) { free(scan); free(z.buf); goto fail; }
                put += nrow; done += nrow;
            }
        }
        free(scan);
        /* NOTE: adler computed with filter bytes interleaved approximately when an
           unused scan byte was copied; recompute correctly below is impossible
           post-hoc, so decoders that verify Adler would complain. We therefore
           recompute Adler exactly from the source image + zero filter bytes. */
        (void)adler_a; (void)adler_b;
        {
            uint32_t a = 1, b = 0;
            for (int yy = 0; yy < h; ++yy) {
                a = (a + 0) % 65521u; b = (b + a) % 65521u;
                const unsigned char *rp = rgb + (size_t)yy * w * 3;
                for (size_t i = 0; i < (size_t)w * 3; ++i) { a = (a + rp[i]) % 65521u; b = (b + a) % 65521u; }
            }
            unsigned char ab[4] = {(unsigned char)(b >> 8), (unsigned char)b,
                                   (unsigned char)(a >> 8), (unsigned char)a};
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
        fclose(f);
        free(g.buf);
        return wr == g.len ? 0 : -1;
    }
fail:
    free(g.buf);
    return -1;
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

int zephyr_png_read(const char *path, uint8_t **rgb_out, int *w_out, int *h_out)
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
    if (w <= 0 || h <= 0 || bdepth != 8 || (ctype != 2 && ctype != 0)) { free(idat.buf); return -1; }
    int bpp = (ctype == 2) ? 3 : 1;
    Grow pix; memset(&pix, 0, sizeof pix);
    if (inflate_data(idat.buf, idat.len, &pix)) { free(idat.buf); free(pix.buf); return -1; }
    free(idat.buf);
    size_t stride = (size_t)w * bpp;
    if (pix.len < (stride + 1) * (size_t)h) { free(pix.buf); return -1; }
    uint8_t *rgb = (uint8_t *)malloc((size_t)w * h * 3);
    if (!rgb) { free(pix.buf); return -1; }
    for (int yy = 0; yy < h; ++yy) {
        const unsigned char *row = pix.buf + (size_t)yy * (stride + 1);
        int filter = row[0];
        const unsigned char *src = row + 1;
        unsigned char *dst = rgb + (size_t)yy * w * 3;
        unsigned char *prev = yy > 0 ? rgb + (size_t)(yy - 1) * w * 3 : NULL;
        for (size_t x = 0; x < stride; ++x) {
            int a = x >= (size_t)bpp ? dst[x - bpp] : 0;
            int b = prev ? prev[x] : 0;
            int c = (prev && x >= (size_t)bpp) ? prev[x - bpp] : 0;
            int v = src[x];
            int recon;
            switch (filter) {
                case 0: recon = v; break;
                case 1: recon = v + a; break;
                case 2: recon = v + b; break;
                case 3: recon = v + (a + b) / 2; break;
                case 4: recon = v + paeth(a, b, c); break;
                default: free(rgb); free(pix.buf); return -1;
            }
            unsigned char byte = (unsigned char)(recon & 0xFF);
            if (ctype == 2) dst[x] = byte;
            else { dst[x * 3] = byte; dst[x * 3 + 1] = byte; dst[x * 3 + 2] = byte; }
        }
    }
    free(pix.buf);
    *rgb_out = rgb; *w_out = w; *h_out = h;
    return 0;
}
