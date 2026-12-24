/* Archives (aurora_archive.c): what Archive Utility and Files' Compress / Extract use.
 * Formats: zip (stored + deflate, UTF-8 names, CRC-32 checked), tar (ustar + GNU long names + pax path/linkpath) plain or
 * compressed with gzip (zlib), xz (liblzma) or zstd (libzstd), and single .gz/.xz/.zst files.
 * Extraction is for hostile archives: every entry is created below the destination through openat(O_NOFOLLOW) one
 * component at a time (no "..", no absolute names, no writing through symbolic links, no hard links or device nodes;
 * symbolic links only when relative and staying inside), modes lose set-user-ID/set-group-ID/sticky, the total size is
 * capped (AURORA_ARCHIVE_MAX_BYTES and the free space), entries are capped, and zip CRCs and sizes must match.
 * Refused entries are counted and the rest is extracted. */
#ifndef AURORA_ARCHIVE_H
#define AURORA_ARCHIVE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AURORA_ARCHIVE_MAX_BYTES (8ULL << 30)
#define AURORA_ARCHIVE_MAX_ENTRIES 200000

enum aurora_archive_kind { AURORA_AR_NONE, AURORA_AR_ZIP, AURORA_AR_TAR, AURORA_AR_TGZ, AURORA_AR_TXZ, AURORA_AR_TZST,
                           AURORA_AR_GZ, AURORA_AR_XZ, AURORA_AR_ZST };
struct aurora_archive_result { unsigned long files, dirs, links, refused; unsigned long long bytes; char note[256]; };
typedef void (*aurora_archive_entry_fn)(void* data, const char* name, unsigned long long size, bool directory);

enum aurora_archive_kind aurora_archive_kind(const char* path);           /* by name, then by content */
enum aurora_archive_kind aurora_archive_kind_for_name(const char* name);  /* by name only (what to create) */
bool aurora_archive_can(enum aurora_archive_kind kind);                   /* xz/zstd need liblzma/libzstd */
/* Extract into dest (an existing folder). false: nothing usable (result->note says why); refused entries alone are not
 * a failure. */
bool aurora_archive_extract(const char* archive, const char* dest, struct aurora_archive_result* result);
bool aurora_archive_list(const char* archive, aurora_archive_entry_fn fn, void* data, struct aurora_archive_result* result);
/* Create out (must not exist) from paths; names are relative to each path's parent folder. */
bool aurora_archive_create(const char* out, const char* const* paths, int count, struct aurora_archive_result* result);
/* The folder Files extracts into: next to the archive, named after it without its extension(s), " 2"... when taken. */
bool aurora_archive_target(const char* archive, char* folder, size_t size);
#endif
