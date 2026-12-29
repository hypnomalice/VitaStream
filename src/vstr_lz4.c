/* SPDX-License-Identifier: MIT */
#include <vitastream/vitastream.h>
#include <ctype.h>
#include <string.h>

uint64_t vstr_hash_path(const char *path) {
    if (!path) return 0ull;
    while (*path == '/' || *path == '\\') path++;
    uint64_t h = 0xCBF29CE484222325ull;
    char prev = '\0';
    while (*path) {
        char c = (*path == '\\') ? '/' : (char)tolower((unsigned char)*path);
        path++;
        if (c == '/' && prev == '/') continue;
        prev = c;
        h ^= (uint64_t)(uint8_t)c;
        h *= 0x100000001B3ull;
    }
    return h;
}

uint32_t vstr_crc32(const void *data, size_t len) {
    static uint32_t lut[256];
    static bool lut_ready = false;
    if (!lut_ready) {
        for (uint32_t i = 0; i < 256u; ++i) {
            uint32_t c = i;
            for (int b = 0; b < 8; ++b) {
                c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
            }
            lut[i] = c;
        }
        lut_ready = true;
    }
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc = lut[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
    }
    return ~crc;
}

size_t vstr_lz4_compress_bound(size_t src_len) {
    return src_len + (src_len / 255u) + 16u;
}

static inline uint32_t rd32_u(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

/* Clean-room standard LZ4 block compressor (4-byte hash table, 64 KiB max window). */
size_t vstr_lz4_compress(const void *src_void, size_t src_len, void *dst_void, size_t dst_cap) {
    if (!src_void || !dst_void || src_len == 0u) return 0u;
    const uint8_t *src = (const uint8_t *)src_void;
    uint8_t *dst = (uint8_t *)dst_void;

    enum { HASH_BITS = 12, HASH_SIZE = 1 << HASH_BITS, MIN_MATCH = 4, MFLIMIT = 12 };
    uint32_t htab[HASH_SIZE];
    memset(htab, 0xFF, sizeof(htab));

    size_t ip = 0u;
    size_t anchor = 0u;
    size_t op = 0u;
    size_t mflimit = (src_len > MFLIMIT) ? (src_len - MFLIMIT) : 0u;
    size_t matchlimit = (src_len > 5u) ? (src_len - 5u) : 0u;

    while (ip < mflimit) {
        uint32_t v = rd32_u(src + ip);
        uint32_t h = (v * 2654435761u) >> (32 - HASH_BITS);
        uint32_t ref = htab[h];
        htab[h] = (uint32_t)ip;

        if (ref != 0xFFFFFFFFu &&
            ip > ref &&
            (ip - ref) <= 65535u &&
            rd32_u(src + ref) == v) {
            /* Found a match of at least 4 bytes */
            size_t lit_len = ip - anchor;
            size_t mlen = MIN_MATCH;
            while (ip + mlen < matchlimit && src[ref + mlen] == src[ip + mlen]) {
                mlen++;
            }

            /* Reserve token byte */
            if (op + 1u >= dst_cap) return 0u;
            size_t tok_pos = op++;
            uint8_t lit_tok = (lit_len >= 15u) ? 15u : (uint8_t)lit_len;
            uint8_t mat_tok = ((mlen - MIN_MATCH) >= 15u) ? 15u : (uint8_t)(mlen - MIN_MATCH);
            dst[tok_pos] = (uint8_t)((lit_tok << 4) | mat_tok);

            if (lit_len >= 15u) {
                size_t rem = lit_len - 15u;
                while (rem >= 255u) {
                    if (op >= dst_cap) return 0u;
                    dst[op++] = 255u;
                    rem -= 255u;
                }
                if (op >= dst_cap) return 0u;
                dst[op++] = (uint8_t)rem;
            }
            if (op + lit_len > dst_cap) return 0u;
            if (lit_len > 0u) {
                memcpy(dst + op, src + anchor, lit_len);
                op += lit_len;
            }

            /* 16-bit little-endian match offset */
            uint16_t off16 = (uint16_t)(ip - ref);
            if (op + 2u > dst_cap) return 0u;
            dst[op++] = (uint8_t)(off16 & 0xFFu);
            dst[op++] = (uint8_t)(off16 >> 8);

            if (mlen - MIN_MATCH >= 15u) {
                size_t rem = (mlen - MIN_MATCH) - 15u;
                while (rem >= 255u) {
                    if (op >= dst_cap) return 0u;
                    dst[op++] = 255u;
                    rem -= 255u;
                }
                if (op >= dst_cap) return 0u;
                dst[op++] = (uint8_t)rem;
            }

            ip += mlen;
            anchor = ip;
        } else {
            ip++;
        }
    }

    /* Emit final literal sequence (no match offset after last literals) */
    size_t last_lit = src_len - anchor;
    if (op + 1u > dst_cap) return 0u;
    dst[op++] = (uint8_t)(((last_lit >= 15u) ? 15u : last_lit) << 4);
    if (last_lit >= 15u) {
        size_t rem = last_lit - 15u;
        while (rem >= 255u) {
            if (op >= dst_cap) return 0u;
            dst[op++] = 255u;
            rem -= 255u;
        }
        if (op >= dst_cap) return 0u;
        dst[op++] = (uint8_t)rem;
    }
    if (op + last_lit > dst_cap) return 0u;
    if (last_lit > 0u) {
        memcpy(dst + op, src + anchor, last_lit);
        op += last_lit;
    }
    return op;
}

/* Clean-room strict bounds-checked LZ4 block decompressor. */
size_t vstr_lz4_decompress(const void *src_void, size_t src_len, void *dst_void, size_t dst_cap) {
    if (!src_void || !dst_void || src_len == 0u) return 0u;
    const uint8_t *src = (const uint8_t *)src_void;
    uint8_t *dst = (uint8_t *)dst_void;

    size_t ip = 0u;
    size_t op = 0u;

    while (ip < src_len) {
        uint8_t tok = src[ip++];
        size_t lit_len = (size_t)(tok >> 4);
        if (lit_len == 15u) {
            uint8_t s;
            do {
                if (ip >= src_len) return 0u;
                s = src[ip++];
                lit_len += s;
            } while (s == 255u);
        }

        if (lit_len > src_len - ip || lit_len > dst_cap - op) return 0u;
        if (lit_len > 0u) {
            memcpy(dst + op, src + ip, lit_len);
            ip += lit_len;
            op += lit_len;
        }

        /* End of LZ4 block reached immediately after final literal run (last token has match nibble 0) */
        if (ip == src_len) {
            if ((tok & 0x0Fu) != 0u) return 0u;
            break;
        }

        if (ip + 2u > src_len) return 0u;
        uint16_t offset = (uint16_t)((uint16_t)src[ip] | ((uint16_t)src[ip + 1] << 8));
        ip += 2u;
        if (offset == 0u || offset > op) return 0u;

        size_t mlen = (size_t)(tok & 0x0Fu) + 4u;
        if ((tok & 0x0Fu) == 15u) {
            uint8_t s;
            do {
                if (ip >= src_len) return 0u;
                s = src[ip++];
                mlen += s;
            } while (s == 255u);
        }

        if (mlen > dst_cap - op) return 0u;
        size_t mpos = op - offset;
        if (offset >= mlen) {
            memcpy(dst + op, dst + mpos, mlen);
            op += mlen;
        } else {
            /* Overlapping RLE-style match copy */
            for (size_t k = 0; k < mlen; k++) {
                dst[op++] = dst[mpos++];
            }
        }
    }

    return op;
}
