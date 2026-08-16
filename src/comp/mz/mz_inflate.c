/*
 * mz_inflate.c — RFC 1951 DEFLATE decoder (raw, no header).
 *
 * Block types: 0=stored, 1=fixed Huffman, 2=dynamic Huffman.
 * Length/distance codes per RFC 1951 §3.2.5.
 */

#include "mz.h"
#include <stdint.h>
#include <string.h>

/* ─── bitstream reader ─────────────────────────────────────────────────── */

typedef struct {
    const uint8_t *data;
    uint32_t       len;
    uint32_t       pos;
    uint32_t       bits;
    int            nbits;
} BitR;

static void br_init(BitR *bs, const uint8_t *data, uint32_t len) {
    bs->data = data; bs->len = len; bs->pos = 0;
    bs->bits = 0; bs->nbits = 0;
}

static uint32_t br_read(BitR *bs, int n) {
    while (bs->nbits < n) {
        if (bs->pos >= bs->len) return 0;
        bs->bits |= (uint32_t)bs->data[bs->pos++] << bs->nbits;
        bs->nbits += 8;
    }
    uint32_t val = bs->bits & ((1u << n) - 1);
    bs->bits >>= n; bs->nbits -= n;
    return val;
}

/* ─── Huffman decoder ──────────────────────────────────────────────────── */

#define HUFF_MAX_BITS 16
#define HUFF_MAX_SYMS 320

typedef struct {
    uint16_t counts [HUFF_MAX_BITS + 1];
    uint16_t symbols[HUFF_MAX_SYMS];
} Huff;

static void huff_build(Huff *h, const uint8_t *lens, int nsyms) {
    uint16_t offsets[HUFF_MAX_BITS + 1];
    int i;

    memset(h->counts, 0, sizeof(h->counts));
    for (i = 0; i < nsyms; i++) h->counts[lens[i]]++;
    h->counts[0] = 0;

    offsets[0] = 0; offsets[1] = 0;
    for (i = 1; i < HUFF_MAX_BITS; i++)
        offsets[i + 1] = offsets[i] + h->counts[i];

    for (i = 0; i < nsyms; i++)
        if (lens[i]) h->symbols[offsets[lens[i]]++] = (uint16_t)i;
}

static int huff_decode(const Huff *h, BitR *bs) {
    int code = 0, first = 0, idx = 0;
    for (int bits = 1; bits <= HUFF_MAX_BITS; bits++) {
        code |= (int)br_read(bs, 1);
        int count = h->counts[bits];
        if (code - count < first) return h->symbols[idx + (code - first)];
        idx  += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}

/* ─── fixed Huffman tables (built once) ────────────────────────────────── */

static Huff g_fixed_lit;
static Huff g_fixed_dist;
static int  g_fixed_built;

static void build_fixed_tables(void) {
    if (g_fixed_built) return;
    uint8_t lens[320];
    int i;
    for (i = 0;   i <= 143; i++) lens[i] = 8;
    for (i = 144; i <= 255; i++) lens[i] = 9;
    for (i = 256; i <= 279; i++) lens[i] = 7;
    for (i = 280; i <= 287; i++) lens[i] = 8;
    huff_build(&g_fixed_lit, lens, 288);
    for (i = 0; i < 32; i++) lens[i] = 5;
    huff_build(&g_fixed_dist, lens, 32);
    g_fixed_built = 1;
}

/* ─── length / distance / code-length-order tables ─────────────────────── */

static const uint16_t len_base[]   = {
      3,  4,  5,  6,  7,  8,  9, 10,  11, 13, 15, 17,  19, 23, 27, 31,
     35, 43, 51, 59,  67, 83, 99,115, 131,163,195,227, 258
};
static const uint8_t  len_extra[]  = {
    0,0,0,0,0,0,0,0, 1,1,1,1, 2,2,2,2, 3,3,3,3, 4,4,4,4, 5,5,5,5, 0
};
static const uint16_t dist_base[]  = {
       1,    2,    3,    4,    5,    7,    9,   13,
      17,   25,   33,   49,   65,   97,  129,  193,
     257,  385,  513,  769, 1025, 1537, 2049, 3073,
    4097, 6145, 8193,12289,16385,24577
};
static const uint8_t  dist_extra[] = {
    0,0,0,0, 1,1,2,2, 3,3,4,4, 5,5,6,6,
    7,7,8,8, 9,9,10,10, 11,11,12,12, 13,13
};
static const uint8_t  cl_order[]   = {
    16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15
};

/* ─── inflate one block ────────────────────────────────────────────────── */

static int inflate_block(BitR *bs, const Huff *lit, const Huff *dist,
                         uint8_t *out, uint32_t *pos, uint32_t out_max) {
    for (;;) {
        int sym = huff_decode(lit, bs);
        if (sym < 0) return -1;
        if (sym < 256) {
            if (*pos >= out_max) return -1;
            out[(*pos)++] = (uint8_t)sym;
        } else if (sym == 256) {
            return 0;
        } else {
            int li = sym - 257;
            if (li < 0 || li > 28) return -1;
            uint32_t length   = len_base [li] + br_read(bs, len_extra [li]);
            int      di       = huff_decode(dist, bs);
            if (di < 0 || di > 29) return -1;
            uint32_t distance = dist_base[di] + br_read(bs, dist_extra[di]);
            if (distance == 0 || distance > *pos) return -1;
            for (uint32_t j = 0; j < length; j++) {
                if (*pos >= out_max) return -1;
                out[*pos] = out[*pos - distance];
                (*pos)++;
            }
        }
    }
}

/* ─── public entry ─────────────────────────────────────────────────────── */

int mz_inflate(const uint8_t *src, uint32_t src_len,
               uint8_t *dst, uint32_t dst_max, uint32_t *dst_len) {
    if (!src || !dst || !dst_len) return -1;

    BitR bs; br_init(&bs, src, src_len);
    build_fixed_tables();

    uint32_t pos = 0;
    int bfinal;
    do {
        bfinal    = (int)br_read(&bs, 1);
        int btype = (int)br_read(&bs, 2);

        if (btype == 0) {
            /* stored — discard pending bits, align to byte boundary */
            bs.bits = 0; bs.nbits = 0;
            if (bs.pos + 4 > bs.len) return -1;
            uint16_t len = (uint16_t)(src[bs.pos] | (src[bs.pos + 1] << 8));
            bs.pos += 4;  /* skip LEN + NLEN */
            if (bs.pos + len > bs.len) return -1;
            if (pos + len > dst_max) return -1;
            memcpy(dst + pos, src + bs.pos, len);
            pos += len; bs.pos += len;
        }
        else if (btype == 1) {
            if (inflate_block(&bs, &g_fixed_lit, &g_fixed_dist,
                              dst, &pos, dst_max) < 0) return -1;
        }
        else if (btype == 2) {
            int hlit  = (int)br_read(&bs, 5) + 257;
            int hdist = (int)br_read(&bs, 5) + 1;
            int hclen = (int)br_read(&bs, 4) + 4;
            if (hlit + hdist > HUFF_MAX_SYMS) return -1;

            uint8_t cl_lens[19] = {0};
            for (int i = 0; i < hclen; i++)
                cl_lens[cl_order[i]] = (uint8_t)br_read(&bs, 3);

            Huff cl_table;
            huff_build(&cl_table, cl_lens, 19);

            uint8_t code_lens[HUFF_MAX_SYMS] = {0};
            int total = hlit + hdist;
            int ci = 0;
            while (ci < total) {
                int sym = huff_decode(&cl_table, &bs);
                if (sym < 0) return -1;
                if (sym < 16) {
                    code_lens[ci++] = (uint8_t)sym;
                } else if (sym == 16) {
                    if (ci == 0) return -1;
                    int rep = (int)br_read(&bs, 2) + 3;
                    uint8_t prev = code_lens[ci - 1];
                    while (rep-- > 0 && ci < total) code_lens[ci++] = prev;
                } else if (sym == 17) {
                    int rep = (int)br_read(&bs, 3) + 3;
                    while (rep-- > 0 && ci < total) code_lens[ci++] = 0;
                } else if (sym == 18) {
                    int rep = (int)br_read(&bs, 7) + 11;
                    while (rep-- > 0 && ci < total) code_lens[ci++] = 0;
                } else {
                    return -1;
                }
            }

            Huff dyn_lit, dyn_dist;
            huff_build(&dyn_lit,  code_lens,         hlit);
            huff_build(&dyn_dist, code_lens + hlit, hdist);

            if (inflate_block(&bs, &dyn_lit, &dyn_dist,
                              dst, &pos, dst_max) < 0) return -1;
        }
        else {
            return -1;
        }
    } while (!bfinal);

    *dst_len = pos;
    return 0;
}
