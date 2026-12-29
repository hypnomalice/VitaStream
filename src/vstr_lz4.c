/* SPDX-License-Identifier: MIT */
#include <vitastream/vitastream.h>
#include <ctype.h>
#include <stdlib.h>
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

/* Standard IEEE 802.3 CRC-32 lookup table (polynomial 0xEDB88320, thread-safe const). */
static const uint32_t kCrc32Lut[256] = {
    0x00000000u, 0x77073096u, 0xEE0E612Cu, 0x990951BAu, 0x076DC419u, 0x706AF48Fu, 0xE963A535u, 0x9E6495A3u,
    0x0EDB8832u, 0x79DCB8A4u, 0xE0D5E91Eu, 0x97D2D988u, 0x09B64C2Bu, 0x7EB17CBDu, 0xE7B82D07u, 0x90BF1D91u,
    0x1DB71064u, 0x6AB020F2u, 0xF3B97148u, 0x84BE41DEu, 0x1ADAD47Du, 0x6DDDE4EBu, 0xF4D4B551u, 0x83D385C7u,
    0x136C9856u, 0x646BA8C0u, 0xFD62F97Au, 0x8A65C9ECu, 0x14015C4Fu, 0x63066CD9u, 0xFA0F3D63u, 0x8D080DF5u,
    0x3B6E20C8u, 0x4C69105Eu, 0xD56041E4u, 0xA2677172u, 0x3C03E4D1u, 0x4B04D447u, 0xD20D85FDu, 0xA50AB56Bu,
    0x35B5A8FAu, 0x42B2986Cu, 0xDBBBC9D6u, 0xACBCF940u, 0x32D86CE3u, 0x45DF5C75u, 0xDCD60DCFu, 0xABD13D59u,
    0x26D930ACu, 0x51DE003Au, 0xC8D75180u, 0xBFD06116u, 0x21B4F4B5u, 0x56B3C423u, 0xCFBA9599u, 0xB8BDA50Fu,
    0x2802B89Eu, 0x5F058808u, 0xC60CD9B2u, 0xB10BE924u, 0x2F6F7C87u, 0x58684C11u, 0xC1611DABu, 0xB6662D3Du,
    0x76DC4190u, 0x01DB7106u, 0x98D220BCu, 0xEFD5102Au, 0x71B18589u, 0x06B6B51Fu, 0x9FBFE4A5u, 0xE8B8D433u,
    0x7807C9A2u, 0x0F00F934u, 0x9609A88Eu, 0xE10E9818u, 0x7F6A0DBBu, 0x086D3D2Du, 0x91646C97u, 0xE6635C01u,
    0x6B6B51F4u, 0x1C6C6162u, 0x856530D8u, 0xF262004Eu, 0x6C0695EDu, 0x1B01A57Bu, 0x8208F4C1u, 0xF50FC457u,
    0x65B0D9C6u, 0x12B7E950u, 0x8BBEB8EAu, 0xFCB9887Cu, 0x62DD1DDFu, 0x15DA2D49u, 0x8CD37CF3u, 0xFBD44C65u,
    0x4DB26158u, 0x3AB551CEu, 0xA3BC0074u, 0xD4BB30E2u, 0x4ADFA541u, 0x3DD895D7u, 0xA4D1C46Du, 0xD3D6F4FBu,
    0x4369E96Au, 0x346ED9FCu, 0xAD678846u, 0xDA60B8D0u, 0x44042D73u, 0x33031DE5u, 0xAA0A4C5Fu, 0xDD0D7CC9u,
    0x5005713Cu, 0x270241AAu, 0xBE0B1010u, 0xC90C2086u, 0x5768B525u, 0x206F85B3u, 0xB966D409u, 0xCE61E49Fu,
    0x5EDEF90Eu, 0x29D9C998u, 0xB0D09822u, 0xC7D7A8B4u, 0x59B33D17u, 0x2EB40D81u, 0xB7BD5C3Bu, 0xC0BA6CADu,
    0xEDB88320u, 0x9ABFB3B6u, 0x03B6E20Cu, 0x74B1D29Au, 0xEAD54739u, 0x9DD277AFu, 0x04DB2615u, 0x73DC1683u,
    0xE3630B12u, 0x94643B84u, 0x0D6D6A3Eu, 0x7A6A5AA8u, 0xE40ECF0Bu, 0x9309FF9Du, 0x0A00AE27u, 0x7D079EB1u,
    0xF00F9344u, 0x8708A3D2u, 0x1E01F268u, 0x6906C2FEu, 0xF762575Du, 0x806567CBu, 0x196C3671u, 0x6E6B06E7u,
    0xFED41B76u, 0x89D32BE0u, 0x10DA7A5Au, 0x67DD4ACCu, 0xF9B9DF6Fu, 0x8EBEEFF9u, 0x17B7BE43u, 0x60B08ED5u,
    0xD6D6A3E8u, 0xA1D1937Eu, 0x38D8C2C4u, 0x4FDFF252u, 0xD1BB67F1u, 0xA6BC5767u, 0x3FB506DDu, 0x48B2364Bu,
    0xD80D2BDAu, 0xAF0A1B4Cu, 0x36034AF6u, 0x41047A60u, 0xDF60EFC3u, 0xA867DF55u, 0x316E8EEFu, 0x4669BE79u,
    0xCB61B38Cu, 0xBC66831Au, 0x256FD2A0u, 0x5268E236u, 0xCC0C7795u, 0xBB0B4703u, 0x220216B9u, 0x5505262Fu,
    0xC5BA3BBEu, 0xB2BD0B28u, 0x2BB45A92u, 0x5CB36A04u, 0xC2D7FFA7u, 0xB5D0CF31u, 0x2CD99E8Bu, 0x5BDEAE1Du,
    0x9B64C2B0u, 0xEC63F226u, 0x756AA39Cu, 0x026D930Au, 0x9C0906A9u, 0xEB0E363Fu, 0x72076785u, 0x05005713u,
    0x95BF4A82u, 0xE2B87A14u, 0x7BB12BAEu, 0x0CB61B38u, 0x92D28E9Bu, 0xE5D5BE0Du, 0x7CDCEFB7u, 0x0BDBDF21u,
    0x86D3D2D4u, 0xF1D4E242u, 0x68DDB3F8u, 0x1FDA836Eu, 0x81BE16CDu, 0xF6B9265Bu, 0x6FB077E1u, 0x18B74777u,
    0x88085AE6u, 0xFF0F6A70u, 0x66063BCAu, 0x11010B5Cu, 0x8F659EFFu, 0xF862AE69u, 0x616BFFD3u, 0x166CCF45u,
    0xA00AE278u, 0xD70DD2EEu, 0x4E048354u, 0x3903B3C2u, 0xA7672661u, 0xD06016F7u, 0x4969474Du, 0x3E6E77DBu,
    0xAED16A4Au, 0xD9D65ADCu, 0x40DF0B66u, 0x37D83BF0u, 0xA9BCAE53u, 0xDEBB9EC5u, 0x47B2CF7Fu, 0x30B5FFE9u,
    0xBDBDF21Cu, 0xCABAC28Au, 0x53B39330u, 0x24B4A3A6u, 0xBAD03605u, 0xCDD70693u, 0x54DE5729u, 0x23D967BFu,
    0xB3667A2Eu, 0xC4614AB8u, 0x5D681B02u, 0x2A6F2B94u, 0xB40BBE37u, 0xC30C8EA1u, 0x5A05DF1Bu, 0x2D02EF8Du
};

/* Thread-safe one-time Slicing-by-4 CRC-32 table (4x faster than byte-at-a-time) */
static uint32_t g_crc32_slice[4][256];
static volatile int g_crc32_slice_state = 0; /* 0 = uninit, 1 = building, 2 = ready */

static void crc32_ensure_slice_tables(void) {
    if (__atomic_load_n(&g_crc32_slice_state, __ATOMIC_ACQUIRE) == 2) return;
    int expected = 0;
    if (__atomic_compare_exchange_n(&g_crc32_slice_state, &expected, 1, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        for (uint32_t i = 0; i < 256u; ++i) {
            uint32_t c = kCrc32Lut[i];
            g_crc32_slice[0][i] = c;
            c = kCrc32Lut[c & 0xFFu] ^ (c >> 8);
            g_crc32_slice[1][i] = c;
            c = kCrc32Lut[c & 0xFFu] ^ (c >> 8);
            g_crc32_slice[2][i] = c;
            c = kCrc32Lut[c & 0xFFu] ^ (c >> 8);
            g_crc32_slice[3][i] = c;
        }
        __atomic_store_n(&g_crc32_slice_state, 2, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&g_crc32_slice_state, __ATOMIC_ACQUIRE) != 2) {}
    }
}

static inline uint32_t rd_le32_u(const uint8_t *p) {
#if (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__) || defined(__vita__) || defined(_WIN32)
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
#else
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
#endif
}

uint32_t vstr_crc32(const void *data, size_t len) {
    if (!data && len > 0u) return 0u;
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    if (len >= 16u) {
        crc32_ensure_slice_tables();
        while (len >= 4u) {
            uint32_t w = crc ^ rd_le32_u(p);
            crc = g_crc32_slice[3][ w        & 0xFFu] ^
                  g_crc32_slice[2][(w >>  8) & 0xFFu] ^
                  g_crc32_slice[1][(w >> 16) & 0xFFu] ^
                  g_crc32_slice[0][(w >> 24) & 0xFFu];
            p   += 4u;
            len -= 4u;
        }
    }
    while (len > 0u) {
        crc = kCrc32Lut[(crc ^ *p++) & 0xFFu] ^ (crc >> 8);
        len--;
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
    uint32_t *htab = (uint32_t *)malloc((size_t)HASH_SIZE * sizeof(uint32_t));
    if (!htab) return 0u;
    memset(htab, 0xFF, (size_t)HASH_SIZE * sizeof(uint32_t));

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
            if (op + 1u >= dst_cap) { free(htab); return 0u; }
            size_t tok_pos = op++;
            uint8_t lit_tok = (lit_len >= 15u) ? 15u : (uint8_t)lit_len;
            uint8_t mat_tok = ((mlen - MIN_MATCH) >= 15u) ? 15u : (uint8_t)(mlen - MIN_MATCH);
            dst[tok_pos] = (uint8_t)((lit_tok << 4) | mat_tok);

            if (lit_len >= 15u) {
                size_t rem = lit_len - 15u;
                while (rem >= 255u) {
                    if (op >= dst_cap) { free(htab); return 0u; }
                    dst[op++] = 255u;
                    rem -= 255u;
                }
                if (op >= dst_cap) { free(htab); return 0u; }
                dst[op++] = (uint8_t)rem;
            }
            if (lit_len > dst_cap - op) { free(htab); return 0u; }
            if (lit_len > 0u) {
                memcpy(dst + op, src + anchor, lit_len);
                op += lit_len;
            }

            /* 16-bit little-endian match offset */
            uint16_t off16 = (uint16_t)(ip - ref);
            if (dst_cap - op < 2u) { free(htab); return 0u; }
            dst[op++] = (uint8_t)(off16 & 0xFFu);
            dst[op++] = (uint8_t)(off16 >> 8);

            if (mlen - MIN_MATCH >= 15u) {
                size_t rem = (mlen - MIN_MATCH) - 15u;
                while (rem >= 255u) {
                    if (op >= dst_cap) { free(htab); return 0u; }
                    dst[op++] = 255u;
                    rem -= 255u;
                }
                if (op >= dst_cap) { free(htab); return 0u; }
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
    if (op >= dst_cap) { free(htab); return 0u; }
    dst[op++] = (uint8_t)(((last_lit >= 15u) ? 15u : last_lit) << 4);
    if (last_lit >= 15u) {
        size_t rem = last_lit - 15u;
        while (rem >= 255u) {
            if (op >= dst_cap) { free(htab); return 0u; }
            dst[op++] = 255u;
            rem -= 255u;
        }
        if (op >= dst_cap) { free(htab); return 0u; }
        dst[op++] = (uint8_t)rem;
    }
    if (last_lit > dst_cap - op) { free(htab); return 0u; }
    if (last_lit > 0u) {
        memcpy(dst + op, src + anchor, last_lit);
        op += last_lit;
    }
    free(htab);
    return op;
}

static inline void vstr_copy8(uint8_t *dst, const uint8_t *src) {
    memcpy(dst, src, 8u);
}

static inline void vstr_wild_copy8(uint8_t *dst, const uint8_t *src, const uint8_t *dst_end) {
    do {
        vstr_copy8(dst, src);
        dst += 8u;
        src += 8u;
    } while (dst < dst_end);
}

/* Clean-room strict bounds-checked LZ4 block decompressor with inline 8B/16B wild-copy fast path. */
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
                if (lit_len > SIZE_MAX - (size_t)s) return 0u;
                lit_len += (size_t)s;
                if (lit_len > src_len - ip || lit_len > dst_cap - op) return 0u;
            } while (s == 255u);
        }

        if (lit_len > src_len - ip || lit_len > dst_cap - op) return 0u;
        if (lit_len > 0u) {
            if (lit_len <= 16u && (src_len - ip) >= 16u && (dst_cap - op) >= 16u) {
                vstr_copy8(dst + op, src + ip);
                if (lit_len > 8u) vstr_copy8(dst + op + 8u, src + ip + 8u);
            } else {
                memcpy(dst + op, src + ip, lit_len);
            }
            ip += lit_len;
            op += lit_len;
        }

        /* End of LZ4 block reached immediately after final literal run (last token has match nibble 0) */
        if (ip == src_len) {
            if ((tok & 0x0Fu) != 0u) return 0u;
            break;
        }

        if (src_len - ip < 2u) return 0u;
        uint16_t offset = (uint16_t)((uint16_t)src[ip] | ((uint16_t)src[ip + 1] << 8));
        ip += 2u;
        if (offset == 0u || offset > op) return 0u;

        size_t mlen = (size_t)(tok & 0x0Fu) + 4u;
        if ((tok & 0x0Fu) == 15u) {
            uint8_t s;
            do {
                if (ip >= src_len) return 0u;
                s = src[ip++];
                if (mlen > SIZE_MAX - (size_t)s) return 0u;
                mlen += (size_t)s;
                if (mlen > dst_cap - op) return 0u;
            } while (s == 255u);
        }

        if (mlen > dst_cap - op) return 0u;
        size_t mpos = op - offset;
        if (offset >= 8u && (dst_cap - op) >= mlen + 8u) {
            /* Fast inline 8-byte wild-copy (avoids libc memcpy call overhead on hot matches) */
            vstr_wild_copy8(dst + op, dst + mpos, dst + op + mlen);
            op += mlen;
        } else if (offset >= mlen) {
            memcpy(dst + op, dst + mpos, mlen);
            op += mlen;
        } else if (offset == 1u) {
            memset(dst + op, dst[mpos], mlen);
            op += mlen;
        } else {
            /* Fast overlap pattern expansion: seed `offset` bytes then double up to `mlen` */
            size_t written = offset;
            if (written > mlen) written = mlen;
            memcpy(dst + op, dst + mpos, written);
            while (written < mlen) {
                size_t chunk = mlen - written;
                if (chunk > written) chunk = written;
                if (chunk <= 8u && (dst_cap - (op + written)) >= 8u && written >= 8u) {
                    vstr_copy8(dst + op + written, dst + op);
                } else {
                    memcpy(dst + op + written, dst + op, chunk);
                }
                written += chunk;
            }
            op += mlen;
        }
    }

    return op;
}
