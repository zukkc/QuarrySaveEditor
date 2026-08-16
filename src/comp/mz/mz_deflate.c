/*
 * mz_deflate.c — RFC 1951 DEFLATE encoder, RFC 1950 zlib wrap, Adler-32, CRC-32.
 *
 * Strategy:
 *   - LZ77 match finder: hash chain (3-byte hash, 32K window, depth 32)
 *   - Tokens buffered per block (16K), encoded as:
 *       BTYPE=00 stored   if dynamic estimate exceeds raw size
 *       BTYPE=10 dynamic  otherwise
 *     BTYPE=01 fixed kept only for the tiny-input literals fast path.
 *   - Canonical Huffman via priority-queue merge with zlib-style overflow
 *     fixup (15-bit cap on LL/D, 7-bit on code-length alphabet).
 *
 * Output is RFC 1951 compliant; reads back through any inflater.
 */

#include "mz.h"
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

/* ─── bit writer ─────────────────────────────────────────────────────── */

typedef struct {
    uint8_t *dst; uint32_t dst_max, pos, bits; int nbits, err;
} BitW;

static void bw_init(BitW *w, uint8_t *dst, uint32_t dst_max) {
    w->dst = dst; w->dst_max = dst_max;
    w->pos = 0; w->bits = 0; w->nbits = 0; w->err = 0;
}

static void bw_write(BitW *w, uint32_t val, int n) {
    w->bits |= (val & ((1u << n) - 1)) << w->nbits;
    w->nbits += n;
    while (w->nbits >= 8) {
        if (w->pos >= w->dst_max) { w->err = 1; return; }
        w->dst[w->pos++] = (uint8_t)(w->bits & 0xFF);
        w->bits >>= 8; w->nbits -= 8;
    }
}

static void bw_flush_byte(BitW *w) {
    if (w->nbits > 0) {
        if (w->pos >= w->dst_max) { w->err = 1; return; }
        w->dst[w->pos++] = (uint8_t)(w->bits & 0xFF);
        w->bits = 0; w->nbits = 0;
    }
}

static uint32_t bit_reverse(uint32_t v, int n) {
    uint32_t r = 0;
    for (int i = 0; i < n; i++) { r = (r << 1) | (v & 1); v >>= 1; }
    return r;
}

/* ─── tables ─────────────────────────────────────────────────────────── */

static const uint16_t len_base[]   = { 3,4,5,6,7,8,9,10, 11,13,15,17, 19,23,27,31,
    35,43,51,59, 67,83,99,115, 131,163,195,227, 258 };
static const uint8_t  len_extra[]  = { 0,0,0,0,0,0,0,0, 1,1,1,1, 2,2,2,2,
    3,3,3,3, 4,4,4,4, 5,5,5,5, 0 };
static const uint16_t dist_base[]  = { 1,2,3,4, 5,7,9,13, 17,25,33,49, 65,97,129,193,
    257,385,513,769, 1025,1537,2049,3073, 4097,6145,8193,12289, 16385,24577 };
static const uint8_t  dist_extra[] = { 0,0,0,0, 1,1,2,2, 3,3,4,4, 5,5,6,6,
    7,7,8,8, 9,9,10,10, 11,11,12,12, 13,13 };

static int length_to_sym(uint32_t len) {
    for (int i = 28; i >= 0; i--) if (len >= len_base[i]) return 257 + i;
    return 257;
}
static int distance_to_sym(uint32_t d) {
    for (int i = 29; i >= 0; i--) if (d >= dist_base[i]) return i;
    return 0;
}

/* ─── match finder ───────────────────────────────────────────────────── */

#define MZ_WINDOW     32768u
#define MZ_HASH_BITS  15
#define MZ_HASH_SIZE  (1u << MZ_HASH_BITS)
#define MZ_MIN_MATCH  3
#define MZ_MAX_MATCH  258
#define MZ_MAX_CHAIN  32

static uint32_t hash3(const uint8_t *p) {
    return ((uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2]) * 2654435761u
           >> (32 - MZ_HASH_BITS);
}

static uint32_t find_match(const uint8_t *src, uint32_t pos, uint32_t len,
                           int32_t *head, int32_t *prev, uint32_t *mdist) {
    if (pos + MZ_MIN_MATCH > len) return 0;
    uint32_t h = hash3(src + pos);
    int32_t cur = head[h];
    uint32_t best_len = 0, best_dist = 0;
    int chain = MZ_MAX_CHAIN;
    uint32_t max_scan = len - pos;
    if (max_scan > MZ_MAX_MATCH) max_scan = MZ_MAX_MATCH;
    while (cur >= 0 && chain-- > 0) {
        uint32_t dist = pos - (uint32_t)cur;
        if (dist == 0 || dist > MZ_WINDOW) break;
        if (best_len >= MZ_MIN_MATCH &&
            (best_len >= max_scan ||
             src[cur + best_len] != src[pos + best_len]))
            goto next;
        uint32_t n = 0;
        while (n < max_scan && src[cur + n] == src[pos + n]) n++;
        if (n > best_len) {
            best_len = n; best_dist = dist;
            if (n == MZ_MAX_MATCH) break;
        }
    next:
        cur = prev[(uint32_t)cur & (MZ_WINDOW - 1)];
    }
    if (best_len >= MZ_MIN_MATCH) { *mdist = best_dist; return best_len; }
    return 0;
}

/* ─── Huffman construction (length limited) ──────────────────────────── */

#define NLIT_SYM    286
#define NDIST_SYM    30
#define NCL_SYM      19
#define MAX_BITS     15
#define MAX_CLBITS    7

typedef struct { uint32_t freq; int16_t left, right; } HNode;

static void assign_depths(const HNode *nodes, int16_t idx, int depth,
                          int nsyms, uint8_t *lens) {
    if (idx < nsyms) {
        /* Cap at 31; huff_limit_lengths handles the actual max-bits clamp. */
        lens[idx] = (uint8_t)(depth > 31 ? 31 : depth);
        return;
    }
    assign_depths(nodes, nodes[idx].left,  depth + 1, nsyms, lens);
    assign_depths(nodes, nodes[idx].right, depth + 1, nsyms, lens);
}

static int huff_build_lengths(const uint32_t *freq, int nsyms, uint8_t *lens) {
    memset(lens, 0, nsyms);
    HNode nodes[2 * NLIT_SYM];
    int16_t heap[NLIT_SYM + 1];
    int heap_n = 0;

    for (int i = 0; i < nsyms; i++) {
        if (freq[i] == 0) continue;
        nodes[i].freq = freq[i];
        nodes[i].left = nodes[i].right = -1;
        heap[heap_n++] = (int16_t)i;
    }
    if (heap_n == 0) return 0;
    if (heap_n == 1) { lens[heap[0]] = 1; return 1; }

    #define HLT(a,b) (nodes[a].freq < nodes[b].freq)
    for (int i = 1; i < heap_n; i++) {
        int16_t x = heap[i]; int j = i;
        while (j > 0 && HLT(x, heap[j - 1])) { heap[j] = heap[j - 1]; j--; }
        heap[j] = x;
    }
    #undef HLT

    int next_node = nsyms;
    while (heap_n >= 2) {
        int16_t a = heap[0], b = heap[1];
        for (int i = 2; i < heap_n; i++) heap[i - 2] = heap[i];
        heap_n -= 2;
        int16_t m = (int16_t)next_node++;
        nodes[m].freq = nodes[a].freq + nodes[b].freq;
        nodes[m].left = a; nodes[m].right = b;
        int pos = 0;
        while (pos < heap_n && nodes[heap[pos]].freq <= nodes[m].freq) pos++;
        for (int i = heap_n; i > pos; i--) heap[i] = heap[i - 1];
        heap[pos] = m;
        heap_n++;
    }
    assign_depths(nodes, heap[0], 0, nsyms, lens);
    int nz = 0;
    for (int i = 0; i < nsyms; i++) if (lens[i]) nz++;
    return nz;
}

static void huff_limit_lengths(const uint32_t *freq, int nsyms,
                               int max_bits, uint8_t *lens) {
    int cur_max = 0;
    for (int i = 0; i < nsyms; i++) if (lens[i] > cur_max) cur_max = lens[i];
    if (cur_max <= max_bits) return;

    int bl_count[33] = {0};
    for (int i = 0; i < nsyms; i++) bl_count[lens[i]]++;
    bl_count[0] = 0;

    int overflow = 0;
    for (int b = max_bits + 1; b <= cur_max; b++) overflow += bl_count[b];

    while (overflow > 0) {
        int b = max_bits - 1;
        while (b > 0 && bl_count[b] == 0) b--;
        if (b == 0) break;
        bl_count[b]--;
        bl_count[b + 1] += 2;
        bl_count[cur_max]--;
        overflow -= 2;
    }
    for (int b = cur_max; b > max_bits; b--) {
        bl_count[max_bits] += bl_count[b];
        bl_count[b] = 0;
    }

    int used[NLIT_SYM]; int nu = 0;
    for (int i = 0; i < nsyms; i++) if (lens[i]) used[nu++] = i;
    for (int i = 1; i < nu; i++) {
        int x = used[i]; int j = i;
        while (j > 0 && (freq[used[j - 1]] > freq[x] ||
               (freq[used[j - 1]] == freq[x] && used[j - 1] > x))) {
            used[j] = used[j - 1]; j--;
        }
        used[j] = x;
    }
    int ui = 0;
    memset(lens, 0, nsyms);
    for (int b = max_bits; b >= 1; b--) {
        int k = bl_count[b];
        for (int i = 0; i < k && ui < nu; i++, ui++)
            lens[used[ui]] = (uint8_t)b;
    }
}

static void huff_gen_codes(const uint8_t *lens, int nsyms, uint16_t *codes) {
    int bl_count[MAX_BITS + 2] = {0};
    for (int i = 0; i < nsyms; i++) bl_count[lens[i]]++;
    bl_count[0] = 0;
    uint32_t next_code[MAX_BITS + 2] = {0};
    uint32_t code = 0;
    for (int bits = 1; bits <= MAX_BITS + 1; bits++) {
        code = (code + bl_count[bits - 1]) << 1;
        next_code[bits] = code;
    }
    for (int i = 0; i < nsyms; i++)
        codes[i] = lens[i] ? (uint16_t)next_code[lens[i]]++ : 0;
}

static void emit_code(BitW *w, uint16_t code, uint8_t nbits) {
    bw_write(w, bit_reverse(code, nbits), nbits);
}

/* ─── token buffer + RLE encode of code-length sequence ──────────────── */

#define MZ_BLOCK_TOKENS 16384u

typedef struct { uint16_t ll, ext, dist; } DToken;

static int rle_lengths(const uint8_t *lens, int n,
                       uint8_t *out_syms, uint8_t *out_ext) {
    int m = 0, i = 0;
    while (i < n) {
        int run = 1;
        while (i + run < n && lens[i + run] == lens[i]) run++;
        int left = run;
        if (lens[i] == 0) {
            while (left > 0) {
                if (left < 3) { out_syms[m] = 0; out_ext[m++] = 0; left--; }
                else if (left <= 10) {
                    out_syms[m] = 17; out_ext[m++] = (uint8_t)(left - 3); left = 0;
                } else {
                    int k = left > 138 ? 138 : left;
                    out_syms[m] = 18; out_ext[m++] = (uint8_t)(k - 11);
                    left -= k;
                }
            }
        } else {
            out_syms[m] = lens[i]; out_ext[m++] = 0;
            left = run - 1;
            while (left >= 3) {
                int k = left > 6 ? 6 : left;
                out_syms[m] = 16; out_ext[m++] = (uint8_t)(k - 3);
                left -= k;
            }
            while (left-- > 0) { out_syms[m] = lens[i]; out_ext[m++] = 0; }
        }
        i += run;
    }
    return m;
}

static const uint8_t cl_order[NCL_SYM] = {
    16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15
};

/* ─── block emitters ─────────────────────────────────────────────────── */

static int emit_dynamic_block(BitW *w, int is_final,
                              const DToken *toks, uint32_t ntoks,
                              uint32_t *freq_ll, uint32_t *freq_d) {
    freq_ll[256] = freq_ll[256] ? freq_ll[256] : 1;
    int any_dist = 0;
    for (int i = 0; i < NDIST_SYM; i++) if (freq_d[i]) { any_dist = 1; break; }

    uint8_t  ll_lens[NLIT_SYM];
    uint16_t ll_codes[NLIT_SYM];
    huff_build_lengths(freq_ll, NLIT_SYM, ll_lens);
    huff_limit_lengths(freq_ll, NLIT_SYM, MAX_BITS, ll_lens);
    huff_gen_codes    (ll_lens, NLIT_SYM, ll_codes);

    uint8_t  d_lens[NDIST_SYM];
    uint16_t d_codes[NDIST_SYM];
    if (any_dist) {
        huff_build_lengths(freq_d, NDIST_SYM, d_lens);
        huff_limit_lengths(freq_d, NDIST_SYM, MAX_BITS, d_lens);
        huff_gen_codes    (d_lens, NDIST_SYM, d_codes);
    } else {
        memset(d_lens, 0, NDIST_SYM);
        d_lens[0] = 1;
        huff_gen_codes(d_lens, NDIST_SYM, d_codes);
    }

    int hlit = NLIT_SYM;
    while (hlit > 257 && ll_lens[hlit - 1] == 0) hlit--;
    int hdist = NDIST_SYM;
    while (hdist > 1 && d_lens[hdist - 1] == 0) hdist--;

    uint8_t concat[NLIT_SYM + NDIST_SYM];
    memcpy(concat,         ll_lens, hlit);
    memcpy(concat + hlit,  d_lens,  hdist);

    uint8_t cl_syms[NLIT_SYM + NDIST_SYM];
    uint8_t cl_ext [NLIT_SYM + NDIST_SYM];
    int n_cl = rle_lengths(concat, hlit + hdist, cl_syms, cl_ext);

    uint32_t freq_cl[NCL_SYM] = {0};
    for (int i = 0; i < n_cl; i++) freq_cl[cl_syms[i]]++;

    uint8_t  cl_lens[NCL_SYM];
    uint16_t cl_codes[NCL_SYM];
    huff_build_lengths(freq_cl, NCL_SYM, cl_lens);
    huff_limit_lengths(freq_cl, NCL_SYM, MAX_CLBITS, cl_lens);
    huff_gen_codes    (cl_lens, NCL_SYM, cl_codes);

    int hclen = NCL_SYM;
    while (hclen > 4 && cl_lens[cl_order[hclen - 1]] == 0) hclen--;

    bw_write(w, is_final ? 1u : 0u, 1);
    bw_write(w, 2u, 2);
    bw_write(w, (uint32_t)(hlit  - 257), 5);
    bw_write(w, (uint32_t)(hdist -   1), 5);
    bw_write(w, (uint32_t)(hclen -   4), 4);

    for (int i = 0; i < hclen; i++)
        bw_write(w, cl_lens[cl_order[i]], 3);

    for (int i = 0; i < n_cl; i++) {
        uint8_t sym = cl_syms[i];
        emit_code(w, cl_codes[sym], cl_lens[sym]);
        if      (sym == 16) bw_write(w, cl_ext[i], 2);
        else if (sym == 17) bw_write(w, cl_ext[i], 3);
        else if (sym == 18) bw_write(w, cl_ext[i], 7);
    }

    for (uint32_t i = 0; i < ntoks; i++) {
        uint16_t ll = toks[i].ll;
        emit_code(w, ll_codes[ll], ll_lens[ll]);
        if (ll >= 257) {
            int lidx = ll - 257;
            uint32_t lv = toks[i].ext;
            if (len_extra[lidx])
                bw_write(w, lv - len_base[lidx], len_extra[lidx]);
            uint32_t dv = toks[i].dist;
            int dsym = distance_to_sym(dv);
            emit_code(w, d_codes[dsym], d_lens[dsym]);
            if (dist_extra[dsym])
                bw_write(w, dv - dist_base[dsym], dist_extra[dsym]);
        }
    }
    emit_code(w, ll_codes[256], ll_lens[256]);
    return w->err ? -1 : 0;
}

static int emit_stored_block(BitW *w, int is_final,
                             const uint8_t *data, uint32_t len) {
    bw_write(w, is_final ? 1u : 0u, 1);
    bw_write(w, 0u, 2);
    bw_flush_byte(w);
    if (w->err) return -1;
    if (w->pos + 4 + len > w->dst_max) { w->err = 1; return -1; }
    uint16_t l  = (uint16_t)len;
    uint16_t nl = (uint16_t)~len;
    w->dst[w->pos++] = (uint8_t)(l  & 0xFF);
    w->dst[w->pos++] = (uint8_t)(l  >> 8);
    w->dst[w->pos++] = (uint8_t)(nl & 0xFF);
    w->dst[w->pos++] = (uint8_t)(nl >> 8);
    memcpy(w->dst + w->pos, data, len);
    w->pos += len;
    return 0;
}

static uint32_t estimate_block_bits(const DToken *toks, uint32_t ntoks,
                                    const uint8_t *ll_lens,
                                    const uint8_t *d_lens) {
    uint32_t bits = 0;
    for (uint32_t i = 0; i < ntoks; i++) {
        uint16_t ll = toks[i].ll;
        bits += ll_lens[ll];
        if (ll >= 257) {
            int lidx = ll - 257;
            bits += len_extra[lidx];
            int dsym = distance_to_sym(toks[i].dist);
            bits += d_lens[dsym] + dist_extra[dsym];
        }
    }
    return bits;
}

/* ─── fixed-Huffman fast path for tiny inputs ────────────────────────── */

static void emit_fixed_litlen(BitW *w, int sym) {
    uint32_t code; int nbits;
    if      (sym <= 143) { code = 0x030u + sym;             nbits = 8; }
    else if (sym <= 255) { code = 0x190u + (sym - 144);     nbits = 9; }
    else if (sym <= 279) { code = 0x000u + (sym - 256);     nbits = 7; }
    else                 { code = 0x0C0u + (sym - 280);     nbits = 8; }
    bw_write(w, bit_reverse(code, nbits), nbits);
}

static int emit_fixed_literals_only(BitW *w, const uint8_t *src, uint32_t n,
                                    int is_final) {
    bw_write(w, is_final ? 1u : 0u, 1);
    bw_write(w, 1u, 2);
    for (uint32_t i = 0; i < n; i++) emit_fixed_litlen(w, src[i]);
    emit_fixed_litlen(w, 256);
    return w->err ? -1 : 0;
}

/* ─── public encoder ─────────────────────────────────────────────────── */

int mz_deflate(const uint8_t *src, uint32_t src_len,
               uint8_t *dst, uint32_t dst_max, uint32_t *dst_len) {
    if (!dst || !dst_len) return -1;
    if (src_len > 0 && !src) return -1;

    BitW w; bw_init(&w, dst, dst_max);

    if (src_len < 16) {
        if (emit_fixed_literals_only(&w, src, src_len, 1) < 0) return -1;
        bw_flush_byte(&w);
        if (w.err) return -1;
        *dst_len = w.pos;
        return 0;
    }

    int32_t *head = (int32_t *)malloc(MZ_HASH_SIZE * sizeof(int32_t));
    int32_t *prev = (int32_t *)malloc(MZ_WINDOW    * sizeof(int32_t));
    DToken  *toks = (DToken  *)malloc(MZ_BLOCK_TOKENS * sizeof(DToken));
    if (!head || !prev || !toks) { free(head); free(prev); free(toks); return -1; }
    for (uint32_t i = 0; i < MZ_HASH_SIZE; i++) head[i] = -1;

    uint32_t pos = 0;
    while (pos < src_len) {
        uint32_t ntoks = 0;
        uint32_t freq_ll[NLIT_SYM]  = {0};
        uint32_t freq_d [NDIST_SYM] = {0};
        uint32_t block_start = pos;

        while (ntoks < MZ_BLOCK_TOKENS && pos < src_len) {
            uint32_t mdist = 0;
            uint32_t mlen  = find_match(src, pos, src_len, head, prev, &mdist);
            if (pos + MZ_MIN_MATCH <= src_len) {
                uint32_t h = hash3(src + pos);
                prev[pos & (MZ_WINDOW - 1)] = head[h];
                head[h] = (int32_t)pos;
            }
            if (mlen >= MZ_MIN_MATCH) {
                int lsym = length_to_sym(mlen);
                int dsym = distance_to_sym(mdist);
                toks[ntoks].ll   = (uint16_t)lsym;
                toks[ntoks].ext  = (uint16_t)mlen;
                toks[ntoks].dist = (uint16_t)mdist;
                ntoks++;
                freq_ll[lsym]++; freq_d[dsym]++;
                for (uint32_t k = 1; k < mlen && pos + k + MZ_MIN_MATCH <= src_len; k++) {
                    uint32_t p2 = pos + k;
                    uint32_t h2 = hash3(src + p2);
                    prev[p2 & (MZ_WINDOW - 1)] = head[h2];
                    head[h2] = (int32_t)p2;
                }
                pos += mlen;
            } else {
                toks[ntoks].ll   = src[pos];
                toks[ntoks].ext  = 0;
                toks[ntoks].dist = 0;
                ntoks++;
                freq_ll[src[pos]]++;
                pos++;
            }
        }

        int is_final = (pos >= src_len);

        uint32_t freq_ll_copy[NLIT_SYM], freq_d_copy[NDIST_SYM];
        memcpy(freq_ll_copy, freq_ll, sizeof(freq_ll));
        memcpy(freq_d_copy,  freq_d,  sizeof(freq_d));
        freq_ll_copy[256] = freq_ll_copy[256] ? freq_ll_copy[256] : 1;
        int any_d = 0;
        for (int i = 0; i < NDIST_SYM; i++) if (freq_d_copy[i]) { any_d = 1; break; }

        uint8_t est_ll[NLIT_SYM], est_d[NDIST_SYM];
        huff_build_lengths(freq_ll_copy, NLIT_SYM, est_ll);
        huff_limit_lengths(freq_ll_copy, NLIT_SYM, MAX_BITS, est_ll);
        if (any_d) {
            huff_build_lengths(freq_d_copy, NDIST_SYM, est_d);
            huff_limit_lengths(freq_d_copy, NDIST_SYM, MAX_BITS, est_d);
        } else {
            memset(est_d, 0, NDIST_SYM); est_d[0] = 1;
        }

        uint32_t block_raw_bytes = pos - block_start;
        uint32_t est_bits    = estimate_block_bits(toks, ntoks, est_ll, est_d) + 256;
        uint32_t stored_bits = block_raw_bytes * 8 + 5 * 8;

        int rc = (stored_bits < est_bits)
                 ? emit_stored_block (&w, is_final, src + block_start, block_raw_bytes)
                 : emit_dynamic_block(&w, is_final, toks, ntoks, freq_ll, freq_d);
        if (rc < 0) { free(head); free(prev); free(toks); return -1; }
    }

    bw_flush_byte(&w);
    free(head); free(prev); free(toks);
    if (w.err) return -1;
    *dst_len = w.pos;
    return 0;
}

uint32_t mz_deflate_bound(uint32_t src_len) {
    /* Worst case: every block stored. 5-byte stored-block header per 65535 B,
     * plus a few bytes for final-block alignment / type bits. */
    uint32_t blocks = (src_len + 65534u) / 65535u;
    if (blocks == 0) blocks = 1;
    return src_len + 5u * blocks + 8u;
}

/* ─── checksums + zlib wrap ──────────────────────────────────────────── */

uint32_t mz_adler32(const uint8_t *data, uint32_t len) {
    uint32_t a = 1, b = 0;
    while (len > 0) {
        uint32_t n = len < 5552u ? len : 5552u;
        len -= n;
        for (uint32_t i = 0; i < n; i++) { a += data[i]; b += a; }
        a %= 65521u; b %= 65521u;
        data += n;
    }
    return (b << 16) | a;
}

uint32_t mz_crc32(const uint8_t *data, uint32_t len) {
    static uint32_t table[256];
    static int built = 0;
    if (!built) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1u) ? 0xEDB88320u ^ (c >> 1) : (c >> 1);
            table[i] = c;
        }
        built = 1;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i++)
        c = table[(c ^ data[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

int mz_zlib_inflate(const uint8_t *src, uint32_t src_len,
                    uint8_t *dst, uint32_t dst_max, uint32_t *dst_len) {
    if (src_len < 6) return -1;
    uint8_t cmf = src[0], flg = src[1];
    if ((cmf & 0x0F) != 8) return -1;             /* method must be 8 (deflate) */
    if (((cmf * 256u + flg) % 31u) != 0) return -1;
    if (flg & 0x20) return -1;                    /* preset dictionary unsupported */
    if (mz_inflate(src + 2, src_len - 6, dst, dst_max, dst_len) != 0) return -1;
    uint32_t expected = ((uint32_t)src[src_len - 4] << 24) |
                        ((uint32_t)src[src_len - 3] << 16) |
                        ((uint32_t)src[src_len - 2] <<  8) |
                         (uint32_t)src[src_len - 1];
    if (mz_adler32(dst, *dst_len) != expected) return -2;
    return 0;
}

int mz_zlib_deflate(const uint8_t *src, uint32_t src_len,
                    uint8_t *dst, uint32_t dst_max, uint32_t *dst_len) {
    if (dst_max < 6) return -1;
    dst[0] = 0x78u;     /* CMF: deflate, 32K window */
    dst[1] = 0x9Cu;     /* FLG: default level, header check */
    uint32_t compressed = 0;
    if (mz_deflate(src, src_len, dst + 2, dst_max - 6, &compressed) != 0) return -1;
    uint32_t a = mz_adler32(src, src_len);
    dst[2 + compressed + 0] = (uint8_t)(a >> 24);
    dst[2 + compressed + 1] = (uint8_t)(a >> 16);
    dst[2 + compressed + 2] = (uint8_t)(a >>  8);
    dst[2 + compressed + 3] = (uint8_t)(a      );
    *dst_len = 2 + compressed + 4;
    return 0;
}
