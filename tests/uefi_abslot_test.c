/* Host side of tests/test_uefi_abslot.py: the UEFI loader's update slots (arch/x86_64/uefi/abslot.c) on a disk image, with
   as much firmware as they use: one handle with Disk I/O and Block I/O over the image file.
     abslot IMAGE OUTPUT-FOLDER PATH...   prints "FILE path size" (contents in OUTPUT-FOLDER/N) or "NONE path" for each PATH, then
                                          chooses the slot as at a boot: "SLOT x", "OPTIONS command line", "KERNEL size" (OUTPUT-FOLDER/kernel) or "FACTORY"
   Built for x86_64-windows-gnu, whose calling convention is the UEFI one. */
#define NEXUS_HOSTED 1
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../arch/x86_64/uefi/efi.h"
#include "../arch/x86_64/boot_info.h"

static EFI_BOOT_SERVICES services, *bs = &services; static EFI_HANDLE self;
static const EFI_GUID loaded_image_guid = {0x5B1B31A1, 0x9562, 0x11D2, {0x8E, 0x3F, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
static const EFI_GUID file_system_guid = {0x964E5B22, 0x6459, 0x11D2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
static void print(const char* text) { (void)text; }
static void print_hex(uint64_t value) { (void)value; }
static void serial_print(const char* text) { fputs(text, stdout); }
static void decimal_text(uint64_t value, char* text) { sprintf(text, "%llu", (unsigned long long)value); }
static bool firmware_secure_boot(void) { return false; }
static bool rsa_sha256_verify(const uint8_t* d, uint64_t n, const uint8_t* s, const uint8_t* m) { (void)d; (void)n; (void)s; (void)m; return false; }
static const uint8_t sb_kernel_modulus[256];
#define SB_KERNEL_KEY_PRESENT 1
static bool kernel_header_ok(const struct nexus_kernel_header* h, uint64_t at, uint64_t size) { return h->version == 2 && at < size; }
static uint64_t allocate_outside(uint64_t bytes) { return bytes > 64 << 20 ? 0 : (uint64_t)calloc(1, bytes); }
static EFI_STATUS free_pages(uint64_t memory, UINTN pages) { (void)pages; free((void*)memory); return EFI_SUCCESS; }
static EFI_STATUS read_file(EFI_FILE* root, const CHAR16* path, uint8_t** data, uint64_t* size, uint64_t limit) { (void)root; (void)path; (void)data; (void)size; (void)limit; return EFI_NOT_FOUND; }
static void append_option(struct nexus_boot_info* info, const char* text, uint64_t length) {
    size_t used = strlen(info->cmdline); snprintf(info->cmdline + used, sizeof(info->cmdline) - used, "%s%.*s", used ? " " : "", (int)length, text);
}
#include "../arch/x86_64/uefi/abslot.c"

static FILE* image; static uint64_t image_bytes; static unsigned reads;
static EFI_STATUS disk_read(AB_DISK_IO* io, uint32_t media, uint64_t offset, UINTN size, void* buffer) {
    (void)io; (void)media; reads++;
    if (offset > image_bytes || size > image_bytes - offset) return EFI_NOT_FOUND;
    return _fseeki64(image, (long long)offset, SEEK_SET) || fread(buffer, 1, size, image) != size ? EFI_NOT_FOUND : EFI_SUCCESS;
}
static EFI_STATUS disk_write(AB_DISK_IO* io, uint32_t media, uint64_t offset, UINTN size, const void* buffer) {
    (void)io; (void)media;
    if (offset > image_bytes || size > image_bytes - offset) return EFI_NOT_FOUND;
    return _fseeki64(image, (long long)offset, SEEK_SET) || fwrite(buffer, 1, size, image) != size || fflush(image) ? EFI_NOT_FOUND : EFI_SUCCESS;
}
static AB_DISK_IO disk_io = {0, disk_read, disk_write}; static AB_BLOCK_MEDIA media = {.present = 1, .block_size = 512};
static AB_BLOCK_IO block_io = {.media = &media}; static EFI_LOADED_IMAGE loaded = {.device = &loaded};
static bool same(const EFI_GUID* a, const EFI_GUID* b) { return !memcmp(a, b, sizeof(*a)); }
static EFI_STATUS locate(uint32_t type, const EFI_GUID* protocol, void* key, UINTN* count, EFI_HANDLE** handles) {
    (void)type; (void)key; static EFI_HANDLE one[1] = {&disk_io};
    if (!same(protocol, &disk_io_guid)) { *count = 0; return EFI_NOT_FOUND; }
    *count = 1; *handles = one; return EFI_SUCCESS;
}
static EFI_STATUS protocol(EFI_HANDLE handle, const EFI_GUID* guid, void** interface) {
    if (handle != &disk_io) return EFI_NOT_FOUND;
    if (same(guid, &disk_io_guid)) *interface = &disk_io; else if (same(guid, &block_io_guid)) *interface = &block_io; else return EFI_NOT_FOUND;
    return EFI_SUCCESS;
}
static EFI_STATUS no_image(bool policy, EFI_HANDLE parent, void* path, void* buffer, UINTN size, EFI_HANDLE* child) {
    (void)policy; (void)parent; (void)path; (void)buffer; (void)size; (void)child; return EFI_NOT_FOUND;
}
static void save(const char* folder, const char* name, const void* data, uint64_t size) {
    char path[600]; snprintf(path, sizeof(path), "%s/%s", folder, name); FILE* f = fopen(path, "wb");
    if (!f || fwrite(data, 1, size, f) != size || fclose(f)) { puts("cannot write the output"); exit(3); }
}
int main(int argc, char** argv) {
    if (argc < 3 || !(image = fopen(argv[1], "r+b"))) return 2;
    _fseeki64(image, 0, SEEK_END); image_bytes = (uint64_t)_ftelli64(image);
    services.free_pages = free_pages; services.handle_protocol = protocol;
    services.locate_handle_buffer = locate; services.load_image = (void*)no_image;
    struct ab_volume v; memset(&v, 0, sizeof(v)); v.kind = 2; v.disk = &disk_io; v.block = &block_io; uint8_t* data; uint64_t size;
    bool open = ab_ext4_open(&v);
    for (int i = 3; i < argc; i++) {
        char name[16]; snprintf(name, sizeof(name), "%d", i - 3);
        if (open && !EFI_ERROR(ab_read(&v, argv[i], &data, &size, 16 << 20))) { save(argv[2], name, data, size); printf("FILE %s %llu\n", argv[i], (unsigned long long)size); }
        else printf("NONE %s\n", argv[i]);
    }
    static struct nexus_boot_info info; reads = 0;
    EFI_STATUS status = ab_kernel(&loaded, &info, &data, &size, 16 << 20);
    printf("OPTIONS %s\n", info.cmdline);
    if (EFI_ERROR(status)) puts("FACTORY"); else { save(argv[2], "kernel", data, size); printf("KERNEL %llu\n", (unsigned long long)size); }
    printf("READS %u\n", reads); fclose(image);
    return 0;
}
