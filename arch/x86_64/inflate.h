/* inflate.h - raw DEFLATE (RFC 1951) decoder and CRC-32 for the NexusOS boot loaders.
 *
 * kernel.bin is a compressed image (header version 2, zimage.py): the flat kernel as one raw DEFLATE stream. It is
 * unpacked by zboot.c (BIOS: a 32-bit stub at the start of kernel.bin) and by uefi/bootx64.c (UEFI loader), both of
 * which include this file. Written for NexusOS from RFC 1951 (no third-party code); freestanding: no allocation, no
 * library calls, the includer provides uint8_t/uint16_t/uint32_t.
 *
 * Every read and write is bounds-checked: a damaged or hostile stream ends in an INFLATE_* error code, never in a write
 * outside [out, out + out_size) or a read outside [in, in + in_size). Decoding is table driven: codes up to
 * INFLATE_FAST_BITS long are resolved by one lookup, longer ones canonically (bit by bit). */
#ifndef NEXUS_INFLATE_H
#define NEXUS_INFLATE_H

#define INFLATE_FAST_BITS 10
#define INFLATE_OK 0
#define INFLATE_TRUNCATED (-1)   /* the input ended inside the stream */
#define INFLATE_TOO_LONG (-2)    /* more output than the caller's buffer holds */
#define INFLATE_BAD_DATA (-3)    /* invalid block type, code lengths, symbol or distance */

struct inflate_huffman {
    uint16_t fast[1u << INFLATE_FAST_BITS];   /* next INFLATE_FAST_BITS stream bits -> length << 9 | symbol; 0: longer/invalid */
    uint16_t count[16];                       /* codes of each length (count[0]: unused symbols) */
    uint16_t symbol[288];                     /* symbols in canonical order */
};
struct inflate_stream {
    const uint8_t* in; const uint8_t* in_end;
    uint8_t* out_begin; uint8_t* out; uint8_t* out_end;
    uint32_t bits; unsigned bit_count, overrun;   /* overrun: zero bytes fed past the input's end (top of `bits`) */
    struct inflate_huffman lengths, distances;
};

static void inflate_refill(struct inflate_stream* s) {
    while (s->bit_count <= 24) {
        if (s->in < s->in_end) s->bits |= (uint32_t)*s->in++ << s->bit_count;
        else s->overrun++;
        s->bit_count += 8;
    }
}
/* Phantom bits (past the input's end) sit above the real ones: consuming any means the stream was truncated. */
static int inflate_truncated(const struct inflate_stream* s) { return s->bit_count < s->overrun * 8; }
static uint32_t inflate_bits(struct inflate_stream* s, unsigned n) {   /* n <= 16 */
    if (s->bit_count < n) inflate_refill(s);
    uint32_t value = s->bits & ((1u << n) - 1);
    s->bits >>= n; s->bit_count -= n;
    return value;
}
static int inflate_decode(struct inflate_stream* s, const struct inflate_huffman* h) {
    if (s->bit_count < 15) inflate_refill(s);
    unsigned entry = h->fast[s->bits & ((1u << INFLATE_FAST_BITS) - 1)];
    if (entry) { unsigned length = entry >> 9; s->bits >>= length; s->bit_count -= length; return (int)(entry & 511); }
    int code = 0, first = 0, index = 0; uint32_t bits = s->bits;
    for (unsigned length = 1; length < 16; length++) {
        code |= (int)(bits & 1); bits >>= 1;
        int count = h->count[length];
        if (code - count < first) { s->bits = bits; s->bit_count -= length; return h->symbol[index + (code - first)]; }
        index += count; first += count; first <<= 1; code <<= 1;
    }
    return -1;
}
/* Returns < 0 for an over-subscribed set, 0 for a complete code, > 0 for an incomplete one (codes left unused). */
static int inflate_build(struct inflate_huffman* h, const uint8_t* lengths, unsigned n) {
    for (unsigned i = 0; i < 16; i++) h->count[i] = 0;
    for (unsigned i = 0; i < n; i++) h->count[lengths[i]]++;
    for (unsigned i = 0; i < (1u << INFLATE_FAST_BITS); i++) h->fast[i] = 0;
    if (h->count[0] == n) return 0;   /* no codes at all: decoding anything fails */
    int left = 1;
    for (unsigned length = 1; length < 16; length++) { left <<= 1; left -= h->count[length]; if (left < 0) return left; }
    uint16_t offsets[16]; offsets[1] = 0;
    for (unsigned length = 1; length < 15; length++) offsets[length + 1] = (uint16_t)(offsets[length] + h->count[length]);
    for (unsigned i = 0; i < n; i++) if (lengths[i]) h->symbol[offsets[lengths[i]]++] = (uint16_t)i;
    unsigned code = 0, k = 0;
    for (unsigned length = 1; length <= INFLATE_FAST_BITS; length++, code <<= 1)
        for (unsigned j = 0; j < h->count[length]; j++, k++, code++) {
            unsigned reversed = 0;
            for (unsigned b = 0; b < length; b++) reversed |= ((code >> b) & 1) << (length - 1 - b);
            for (unsigned fill = reversed; fill < (1u << INFLATE_FAST_BITS); fill += 1u << length)
                h->fast[fill] = (uint16_t)(length << 9 | h->symbol[k]);
        }
    return left;
}
static int inflate_codes(struct inflate_stream* s) {
    static const uint16_t length_base[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115,
                                             131, 163, 195, 227, 258};
    static const uint8_t length_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t distance_base[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537,
                                               2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t distance_extra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    for (;;) {
        int symbol = inflate_decode(s, &s->lengths);
        if (inflate_truncated(s)) return INFLATE_TRUNCATED;
        if (symbol < 0) return INFLATE_BAD_DATA;
        if (symbol < 256) {
            if (s->out == s->out_end) return INFLATE_TOO_LONG;
            *s->out++ = (uint8_t)symbol; continue;
        }
        if (symbol == 256) return INFLATE_OK;
        symbol -= 257;
        if (symbol >= 29) return INFLATE_BAD_DATA;
        uint32_t length = length_base[symbol] + inflate_bits(s, length_extra[symbol]);
        int code = inflate_decode(s, &s->distances);
        if (code < 0 || code >= 30) return inflate_truncated(s) ? INFLATE_TRUNCATED : INFLATE_BAD_DATA;
        uint32_t distance = distance_base[code] + inflate_bits(s, distance_extra[code]);
        if (inflate_truncated(s)) return INFLATE_TRUNCATED;
        if (distance > (uint32_t)(s->out - s->out_begin)) return INFLATE_BAD_DATA;
        if (length > (uint32_t)(s->out_end - s->out)) return INFLATE_TOO_LONG;
        const uint8_t* from = s->out - distance;
        while (length--) *s->out++ = *from++;   /* byte by byte: the source may overlap the destination */
    }
}
static int inflate_stored(struct inflate_stream* s) {
    s->bits >>= s->bit_count & 7; s->bit_count &= ~7u;   /* to the byte boundary */
    uint32_t length = inflate_bits(s, 16), check = inflate_bits(s, 16);
    if (inflate_truncated(s)) return INFLATE_TRUNCATED;
    if (length != (~check & 0xFFFF)) return INFLATE_BAD_DATA;
    s->in -= s->bit_count / 8 - s->overrun;   /* whole bytes still buffered go back to the input */
    s->bits = 0; s->bit_count = 0; s->overrun = 0;
    if (length > (uint32_t)(s->in_end - s->in)) return INFLATE_TRUNCATED;
    if (length > (uint32_t)(s->out_end - s->out)) return INFLATE_TOO_LONG;
    while (length--) *s->out++ = *s->in++;
    return INFLATE_OK;
}
static int inflate_fixed(struct inflate_stream* s) {
    uint8_t lengths[288];
    for (unsigned i = 0; i < 288; i++) lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
    inflate_build(&s->lengths, lengths, 288);
    for (unsigned i = 0; i < 30; i++) lengths[i] = 5;
    inflate_build(&s->distances, lengths, 30);
    return inflate_codes(s);
}
static int inflate_dynamic(struct inflate_stream* s) {
    static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    uint8_t lengths[286 + 30];
    unsigned literal_count = inflate_bits(s, 5) + 257, distance_count = inflate_bits(s, 5) + 1, code_count = inflate_bits(s, 4) + 4;
    if (inflate_truncated(s)) return INFLATE_TRUNCATED;
    if (literal_count > 286 || distance_count > 30) return INFLATE_BAD_DATA;
    for (unsigned i = 0; i < 19; i++) lengths[order[i]] = i < code_count ? (uint8_t)inflate_bits(s, 3) : 0;
    if (inflate_truncated(s)) return INFLATE_TRUNCATED;
    if (inflate_build(&s->lengths, lengths, 19) != 0) return INFLATE_BAD_DATA;   /* the code-length code must be complete */
    for (unsigned i = 0; i < literal_count + distance_count; ) {
        int symbol = inflate_decode(s, &s->lengths);
        if (inflate_truncated(s)) return INFLATE_TRUNCATED;
        if (symbol < 0) return INFLATE_BAD_DATA;
        if (symbol < 16) { lengths[i++] = (uint8_t)symbol; continue; }
        uint8_t value = 0; unsigned repeat;
        if (symbol == 16) { if (!i) return INFLATE_BAD_DATA; value = lengths[i - 1]; repeat = 3 + inflate_bits(s, 2); }
        else if (symbol == 17) repeat = 3 + inflate_bits(s, 3);
        else repeat = 11 + inflate_bits(s, 7);
        if (inflate_truncated(s)) return INFLATE_TRUNCATED;
        if (i + repeat > literal_count + distance_count) return INFLATE_BAD_DATA;
        while (repeat--) lengths[i++] = value;
    }
    if (!lengths[256]) return INFLATE_BAD_DATA;   /* no end-of-block code */
    int left = inflate_build(&s->lengths, lengths, literal_count);
    /* an incomplete code is allowed only as one single code of length 1 (RFC 1951 3.2.7; zlib accepts exactly that) */
    if (left < 0 || (left > 0 && (s->lengths.count[1] != 1 || literal_count - s->lengths.count[0] != 1))) return INFLATE_BAD_DATA;
    left = inflate_build(&s->distances, lengths + literal_count, distance_count);
    if (left < 0 || (left > 0 && (s->distances.count[1] != 1 || distance_count - s->distances.count[0] != 1))) return INFLATE_BAD_DATA;
    return inflate_codes(s);
}
/* Unpack the raw DEFLATE stream [in, in + in_size) into [out, out + out_size); *produced = bytes written. */
static int inflate_raw(uint8_t* out, uint32_t out_size, const uint8_t* in, uint32_t in_size, struct inflate_stream* s, uint32_t* produced) {
    s->in = in; s->in_end = in + in_size; s->out_begin = s->out = out; s->out_end = out + out_size;
    s->bits = 0; s->bit_count = 0; s->overrun = 0; *produced = 0;
    for (unsigned last = 0; !last; ) {
        last = inflate_bits(s, 1);
        unsigned type = inflate_bits(s, 2);
        if (inflate_truncated(s)) return INFLATE_TRUNCATED;
        int status = type == 0 ? inflate_stored(s) : type == 1 ? inflate_fixed(s) : type == 2 ? inflate_dynamic(s) : INFLATE_BAD_DATA;
        if (status != INFLATE_OK) return status;
    }
    *produced = (uint32_t)(s->out - s->out_begin);
    return INFLATE_OK;
}
/* CRC-32 (IEEE 802.3, reflected 0xEDB88320; Python's zlib.crc32). */
static uint32_t inflate_crc32(const uint8_t* data, uint32_t size) {
    uint32_t table[256];
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (unsigned k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        table[i] = c;
    }
    uint32_t crc = 0xFFFFFFFFu;
    while (size--) crc = table[(crc ^ *data++) & 255] ^ (crc >> 8);
    return ~crc;
}
#endif
