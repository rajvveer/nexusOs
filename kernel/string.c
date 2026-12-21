/* ============================================================================
 * NexusOS — String Utilities (Implementation)
 * ============================================================================
 * Custom implementations of common string/memory functions.
 * We can't use libc, so we write everything from scratch.
 * ============================================================================ */

#include "string.h"

void uint_to_str(uint32_t value, char* buffer) {
    char reversed[10]; int count = 0;
    do { reversed[count++] = (char)('0' + value % 10); value /= 10; } while (value);
    int out = 0;
    while (count) buffer[out++] = reversed[--count];
    buffer[out] = 0;
}

/* --------------------------------------------------------------------------
 * strlen: Return length of null-terminated string
 * -------------------------------------------------------------------------- */
size_t strlen(const char* str) {
    size_t len = 0;
    while (str[len] != '\0') {
        len++;
    }
    return len;
}

/* --------------------------------------------------------------------------
 * strcmp: Compare two strings. Returns 0 if equal.
 * -------------------------------------------------------------------------- */
int strcmp(const char* s1, const char* s2) {
    while (*s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return *(unsigned char*)s1 - *(unsigned char*)s2;
}

/* --------------------------------------------------------------------------
 * strncmp: Compare up to n characters
 * -------------------------------------------------------------------------- */
int strncmp(const char* s1, const char* s2, size_t n) {
    while (n && *s1 && (*s1 == *s2)) {
        s1++;
        s2++;
        n--;
    }
    if (n == 0) return 0;
    return *(unsigned char*)s1 - *(unsigned char*)s2;
}

/* --------------------------------------------------------------------------
 * strcpy: Copy string src to dest
 * -------------------------------------------------------------------------- */
char* strcpy(char* dest, const char* src) {
    char* d = dest;
    while ((*d++ = *src++) != '\0');
    return dest;
}

/* --------------------------------------------------------------------------
 * strncpy: Copy up to n characters
 * -------------------------------------------------------------------------- */
char* strncpy(char* dest, const char* src, size_t n) {
    size_t i;
    for (i = 0; i < n && src[i] != '\0'; i++) {
        dest[i] = src[i];
    }
    for (; i < n; i++) {
        dest[i] = '\0';
    }
    return dest;
}

/* --------------------------------------------------------------------------
 * strcat: Append src to dest
 * -------------------------------------------------------------------------- */
char* strcat(char* dest, const char* src) {
    char* d = dest;
    while (*d) d++;
    while ((*d++ = *src++) != '\0');
    return dest;
}

#if defined(__x86_64__)
/* --------------------------------------------------------------------------
 * memcpy / memset / memcmp of the native x86-64 kernel
 * --------------------------------------------------------------------------
 * The kernel is built -fno-builtin -mno-sse: these are the only copy loops it has. Nothing here depends on pointer
 * alignment (unaligned loads and stores cost nothing on x86-64); the 32-bit versions below copy byte by byte when a
 * pointer is not 4-byte aligned, 7-15x slower for packet payloads and other odd offsets.
 *   - up to 64 bytes: overlapping 8/4/2-byte moves, every load before the first store;
 *   - up to 256 bytes: 32 bytes a step, the last 32 loaded first;
 *   - above: REP MOVSQ / REP STOSQ and one 8-byte move for the tail.
 * memcpy keeps its memmove behaviour (callers shift buffers in place): any overlap, in either direction.
 * The direction flag is clear in kernel code (SysV ABI; entry.asm clears it on every entry). */
typedef uint64_t __attribute__((may_alias, aligned(1))) unaligned_u64;
typedef uint32_t __attribute__((may_alias, aligned(1))) unaligned_u32;
typedef uint16_t __attribute__((may_alias, aligned(1))) unaligned_u16;
#define LOAD64(p) (*(const unaligned_u64*)(p))
#define STORE64(p, v) (*(unaligned_u64*)(p) = (v))

void* memcpy(void* dest, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dest;
    const uint8_t* s = (const uint8_t*)src;

    if (n <= 16) {
        if (n >= 8) { uint64_t a = LOAD64(s), b = LOAD64(s + n - 8); STORE64(d, a); STORE64(d + n - 8, b); }
        else if (n >= 4) {
            uint32_t a = *(const unaligned_u32*)s, b = *(const unaligned_u32*)(s + n - 4);
            *(unaligned_u32*)d = a; *(unaligned_u32*)(d + n - 4) = b;
        } else if (n >= 2) {
            uint16_t a = *(const unaligned_u16*)s, b = *(const unaligned_u16*)(s + n - 2);
            *(unaligned_u16*)d = a; *(unaligned_u16*)(d + n - 2) = b;
        } else if (n) *d = *s;
        return dest;
    }
    if (n <= 32) {
        uint64_t a = LOAD64(s), b = LOAD64(s + 8), c = LOAD64(s + n - 16), e = LOAD64(s + n - 8);
        STORE64(d, a); STORE64(d + 8, b); STORE64(d + n - 16, c); STORE64(d + n - 8, e);
        return dest;
    }
    if (n <= 64) {
        uint64_t a = LOAD64(s), b = LOAD64(s + 8), c = LOAD64(s + 16), e = LOAD64(s + 24);
        uint64_t f = LOAD64(s + n - 32), g = LOAD64(s + n - 24), h = LOAD64(s + n - 16), t = LOAD64(s + n - 8);
        STORE64(d, a); STORE64(d + 8, b); STORE64(d + 16, c); STORE64(d + 24, e);
        STORE64(d + n - 32, f); STORE64(d + n - 24, g); STORE64(d + n - 16, h); STORE64(d + n - 8, t);
        return dest;
    }
    /* dst inside the source range, above its start: copy backward. The first 8 bytes are loaded before any store. */
    if (d > s && d < s + n) {
        uint64_t head = LOAD64(s);
        size_t i = n;
        while (i >= 8) { i -= 8; STORE64(d + i, LOAD64(s + i)); }
        STORE64(d, head);
        return dest;
    }
    /* Forward (disjoint, or dst below src): a store never reaches source bytes a later step still has to read,
     * except the tail, which is loaded first. */
    if (n <= 256) {
        uint64_t f = LOAD64(s + n - 32), g = LOAD64(s + n - 24), h = LOAD64(s + n - 16), t = LOAD64(s + n - 8);
        size_t i = 0;
        do {
            uint64_t a = LOAD64(s + i), b = LOAD64(s + i + 8), c = LOAD64(s + i + 16), e = LOAD64(s + i + 24);
            STORE64(d + i, a); STORE64(d + i + 8, b); STORE64(d + i + 16, c); STORE64(d + i + 24, e);
            i += 32;
        } while (i < n - 32);
        STORE64(d + n - 32, f); STORE64(d + n - 24, g); STORE64(d + n - 16, h); STORE64(d + n - 8, t);
        return dest;
    }
    uint64_t tail = LOAD64(s + n - 8);
    uint8_t* end = d + n - 8;
    size_t words = n >> 3;
    __asm__ volatile("rep movsq" : "+D"(d), "+S"(s), "+c"(words) : : "memory");
    STORE64(end, tail);
    return dest;
}

void* memset(void* dest, int val, size_t n) {
    uint8_t* d = (uint8_t*)dest;
    uint64_t v = (uint64_t)(uint8_t)val * 0x0101010101010101ULL;   /* broadcast byte -> qword */

    if (n <= 16) {
        if (n >= 8) { STORE64(d, v); STORE64(d + n - 8, v); }
        else if (n >= 4) { *(unaligned_u32*)d = (uint32_t)v; *(unaligned_u32*)(d + n - 4) = (uint32_t)v; }
        else if (n >= 2) { *(unaligned_u16*)d = (uint16_t)v; *(unaligned_u16*)(d + n - 2) = (uint16_t)v; }
        else if (n) *d = (uint8_t)v;
        return dest;
    }
    if (n <= 64) {
        STORE64(d, v); STORE64(d + 8, v); STORE64(d + n - 16, v); STORE64(d + n - 8, v);
        if (n > 32) { STORE64(d + 16, v); STORE64(d + 24, v); STORE64(d + n - 32, v); STORE64(d + n - 24, v); }
        return dest;
    }
    uint8_t* end = d + n - 8;
    size_t words = n >> 3;
    __asm__ volatile("rep stosq" : "+D"(d), "+c"(words) : "a"(v) : "memory");
    STORE64(end, v);
    return dest;
}

int memcmp(const void* s1, const void* s2, size_t n) {
    const uint8_t* a = (const uint8_t*)s1;
    const uint8_t* b = (const uint8_t*)s2;
    while (n >= 8) {
        uint64_t x = LOAD64(a), y = LOAD64(b);
        if (x != y) {   /* little-endian: the lowest differing byte is the first in memory */
            unsigned shift = (unsigned)__builtin_ctzll(x ^ y) & ~7u;
            return (int)((x >> shift) & 255) - (int)((y >> shift) & 255);
        }
        a += 8; b += 8; n -= 8;
    }
    while (n--) {
        if (*a != *b) return *a - *b;
        a++;
        b++;
    }
    return 0;
}
#undef LOAD64
#undef STORE64
#else   /* 32-bit kernel */
/* --------------------------------------------------------------------------
 * memcpy: Copy n bytes from src to dest
 * -------------------------------------------------------------------------- */
/* Phase 48: rep-string accelerated memcpy. The hot caller is fb_flip_legacy's
 * ~3 MB framebuffer copy (4-byte aligned), where a byte loop is ~4x slower.
 * Correctness over speed for the edge cases:
 *   - Overlap: only one caller passes overlapping regions (tcp.c shifts the RX
 *     buffer left, dst < src). A FORWARD copy is safe when dst <= src (we read
 *     each source byte before it could be overwritten). If dst > src we copy
 *     BACKWARD (byte loop) so a future overlapping caller can't corrupt.
 *   - Speed path: when dst <= src AND both are 4-byte aligned, use `rep movsl`
 *     for the bulk and a byte tail. cld guarantees forward direction. */
void* memcpy(void* dest, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dest;
    const uint8_t* s = (const uint8_t*)src;

    /* Backward copy for dst > src overlap (defensive; no current caller hits it). */
    if (d > s && d < s + n) {
        for (size_t i = n; i-- > 0; ) d[i] = s[i];
        return dest;
    }

    /* Aligned fast path: rep movsl for whole dwords, then a byte tail. */
    if ((((uintptr_t)d | (uintptr_t)s) & 3u) == 0) {
        size_t words = n >> 2;
        size_t tail  = n & 3u;
        if (words) {
            __asm__ volatile("cld; rep movsl"
                             : "+D"(d), "+S"(s), "+c"(words)
                             :
                             : "memory");
        }
        while (tail--) *d++ = *s++;
        return dest;
    }

    /* Unaligned / tiny: plain forward byte loop. */
    while (n--) *d++ = *s++;
    return dest;
}

/* --------------------------------------------------------------------------
 * memset: Fill n bytes of dest with value val (Phase 48: rep stosl fast path)
 * -------------------------------------------------------------------------- */
void* memset(void* dest, int val, size_t n) {
    uint8_t* d = (uint8_t*)dest;
    uint8_t  b = (uint8_t)val;

    if (((uintptr_t)d & 3u) == 0 && n >= 4) {
        uint32_t word = (uint32_t)b * 0x01010101u;   /* broadcast byte -> dword */
        size_t words = n >> 2;
        size_t tail  = n & 3u;
        __asm__ volatile("cld; rep stosl"
                         : "+D"(d), "+c"(words)
                         : "a"(word)
                         : "memory");
        while (tail--) *d++ = b;
        return dest;
    }

    while (n--) *d++ = b;
    return dest;
}

/* --------------------------------------------------------------------------
 * memcmp: Compare n bytes of memory
 * -------------------------------------------------------------------------- */
int memcmp(const void* s1, const void* s2, size_t n) {
    const uint8_t* a = (const uint8_t*)s1;
    const uint8_t* b = (const uint8_t*)s2;
    while (n--) {
        if (*a != *b) return *a - *b;
        a++;
        b++;
    }
    return 0;
}
#endif

/* --------------------------------------------------------------------------
 * int_to_str: Convert integer to decimal string
 * -------------------------------------------------------------------------- */
void int_to_str(int value, char* buffer) {
    char temp[32];
    int i = 0;
    int is_negative = 0;

    if (value == 0) {
        buffer[0] = '0';
        buffer[1] = '\0';
        return;
    }

    if (value < 0) {
        is_negative = 1;
        value = -value;
    }

    while (value > 0) {
        temp[i++] = '0' + (value % 10);
        value /= 10;
    }

    int j = 0;
    if (is_negative) {
        buffer[j++] = '-';
    }
    while (i > 0) {
        buffer[j++] = temp[--i];
    }
    buffer[j] = '\0';
}

/* --------------------------------------------------------------------------
 * hex_to_str: Convert uint32 to hex string (with 0x prefix)
 * -------------------------------------------------------------------------- */
void hex_to_str(uint32_t value, char* buffer) {
    const char hex_chars[] = "0123456789ABCDEF";
    buffer[0] = '0';
    buffer[1] = 'x';
    
    for (int i = 7; i >= 0; i--) {
        buffer[2 + (7 - i)] = hex_chars[(value >> (i * 4)) & 0xF];
    }
    buffer[10] = '\0';
}

/* --------------------------------------------------------------------------
 * int_to_hex: Alias for hex_to_str
 * -------------------------------------------------------------------------- */
void int_to_hex(uint32_t value, char* buffer) {
    hex_to_str(value, buffer);
}

/* --------------------------------------------------------------------------
 * strstr: Find first occurrence of needle in haystack
 * -------------------------------------------------------------------------- */
char* strstr(const char* haystack, const char* needle) {
    if (!*needle) return (char*)haystack;
    for (; *haystack; haystack++) {
        const char* h = haystack;
        const char* n = needle;
        while (*h && *n && *h == *n) { h++; n++; }
        if (!*n) return (char*)haystack;
    }
    return NULL;
}
