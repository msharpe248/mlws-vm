/* crc32.c - the CRC-32 of zlib, PNG and Ethernet (polynomial 0xEDB88320,
 * reflected): with the processor's own instructions where the compiler may use
 * them (every 64-bit Apple processor has them), else 8 bytes at a time from
 * tables ("slicing by 8", Kounavis and Berry). */
#include "crc32.h"

#if defined(__ARM_FEATURE_CRC32) && defined(__aarch64__) && !defined(__ARM_BIG_ENDIAN)
#include <arm_acle.h>
#define CRC_ARM 1
#endif

static uint32_t table[8][256]; /* [k][b]: byte b with k zero bytes after it */

void crc32_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        table[0][i] = c;
    }
    for (int k = 1; k < 8; k++)
        for (uint32_t i = 0; i < 256; i++) table[k][i] = table[0][table[k - 1][i] & 0xFF] ^ (table[k - 1][i] >> 8);
}

uint32_t crc32(const void *data, size_t n) {
    const uint8_t *s = data;
    uint32_t c = 0xFFFFFFFFu;
#ifdef CRC_ARM
    for (; n >= 8; s += 8, n -= 8) {
        uint64_t w;
        memcpy(&w, s, 8);
        c = __crc32d(c, w);
    }
    for (; n; s++, n--) c = __crc32b(c, *s);
#else
    for (; n >= 8; s += 8, n -= 8) {
        c ^= (uint32_t)s[0] | (uint32_t)s[1] << 8 | (uint32_t)s[2] << 16 | (uint32_t)s[3] << 24;
        c = table[7][c & 0xFF] ^ table[6][c >> 8 & 0xFF] ^ table[5][c >> 16 & 0xFF] ^ table[4][c >> 24] ^
            table[3][s[4]] ^ table[2][s[5]] ^ table[1][s[6]] ^ table[0][s[7]];
    }
    for (; n; s++, n--) c = table[0][(c ^ *s) & 0xFF] ^ (c >> 8);
#endif
    return c ^ 0xFFFFFFFFu;
}
