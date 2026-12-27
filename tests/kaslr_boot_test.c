/* Host-side check of the loaders' KASLR relocation (arch/x86_64/kaslr_boot.h), driven by tests/test_x64_kaslr_boot.py.
 *
 *   kaslr_boot_test IMAGE TABLE SLIDE OUT    applies TABLE (the unpacked zimage.py table) with SLIDE (hex) to IMAGE
 *                                            (the unpacked flat image) and writes OUT; prints "ok" or the loader's
 *                                            error text, and "untouched" when an error left the image unchanged
 *   kaslr_boot_test choose OPTIONS RANDOM    prints the slide and flags kaslr_choose() picks */
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../arch/x86_64/boot_info.h"
#include "../arch/x86_64/kaslr_boot.h"

static uint8_t* slurp(const char* path, long* size) {
    FILE* f = fopen(path, "rb"); if (!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END); *size = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t* data = malloc(*size ? (size_t)*size : 1);
    if (*size && fread(data, 1, (size_t)*size, f) != (size_t)*size) { perror(path); exit(2); }
    fclose(f); return data;
}
int main(int argc, char** argv) {
    if (argc == 4 && !strcmp(argv[1], "choose")) {
        uint64_t slide = 0; uint32_t flags = 0;
        const char* error = kaslr_choose(argv[2], true, strtoull(argv[3], NULL, 16), NEXUS_KASLR_RDRAND | NEXUS_KASLR_TSC, &slide, &flags);
        printf("%s %llx %x\n", error ? error : "ok", (unsigned long long)slide, flags);
        return 0;
    }
    if (argc != 5) { fprintf(stderr, "usage: kaslr_boot_test IMAGE TABLE SLIDE OUT | choose OPTIONS RANDOM\n"); return 2; }
    long image_size, table_size;
    uint8_t* image = slurp(argv[1], &image_size); uint8_t* table = slurp(argv[2], &table_size);
    uint8_t* before = malloc((size_t)image_size); memcpy(before, image, (size_t)image_size);
    const char* error = kaslr_relocate(image, (uint32_t)image_size, table, (uint32_t)table_size, strtoull(argv[3], NULL, 16));
    if (error) { printf("%s\n%s\n", error, memcmp(before, image, (size_t)image_size) ? "modified" : "untouched"); return 1; }
    FILE* out = fopen(argv[4], "wb"); fwrite(image, 1, (size_t)image_size, out); fclose(out);
    printf("ok\n");
    return 0;
}
