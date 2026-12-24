/* Host-side check of the boot loaders' DEFLATE decoder (arch/x86_64/inflate.h), driven by tests/test_x64_zboot.py.
 *
 *   zboot_inflate_test CASES.BIN   -> one line per case: "<status> <produced> <crc32 of the output> <guards ok>"
 *
 * CASES.BIN: records of u32 input length, u32 output capacity, input bytes. The output buffer sits between guard
 * areas filled with a pattern; "guards ok" = 1 when no byte outside [out, out + capacity) changed (the decoder must
 * never write outside its buffer, whatever the input). The input is copied to an exactly sized heap block so a read
 * past its end would leave the block (run under the test's checks: produced/status must also match zlib). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../arch/x86_64/inflate.h"

#define GUARD 4096
int main(int argc, char** argv) {
    if (argc != 2) { fprintf(stderr, "usage: zboot_inflate_test CASES.BIN\n"); return 2; }
    FILE* f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 2; }
    struct inflate_stream* stream = malloc(sizeof(*stream));
    for (;;) {
        uint32_t header[2];
        if (fread(header, 4, 2, f) != 2) break;
        uint8_t* in = malloc(header[0] ? header[0] : 1);
        if (header[0] && fread(in, 1, header[0], f) != header[0]) { fprintf(stderr, "truncated case file\n"); return 2; }
        uint8_t* area = malloc((size_t)header[1] + 2 * GUARD);
        memset(area, 0xA5, (size_t)header[1] + 2 * GUARD);
        uint32_t produced = 0;
        int status = inflate_raw(area + GUARD, header[1], in, header[0], stream, &produced);
        int guards = 1;
        for (size_t i = 0; i < GUARD; i++)
            if (area[i] != 0xA5 || area[GUARD + header[1] + i] != 0xA5) guards = 0;
        if (produced > header[1]) guards = 0;
        printf("%d %u %08x %d\n", status, produced, inflate_crc32(area + GUARD, produced), guards);
        free(area); free(in);
    }
    free(stream);
    return 0;
}
