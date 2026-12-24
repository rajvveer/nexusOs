/* Persistent crash log, user-space crash reports and the watchdog/debug test triggers (stab3, wave 3; kdebug.h).
 *
 * Kernel crashes (Linux pstore/blk + systemd-pstore in one): at boot (crashlog_boot, root mounted, before init) the
 * kernel makes sure /nexus/crash/pstore.bin exists (128 KiB, created once) and maps it to sectors of the root volume.
 *   - panic(): the other CPUs are parked (crash_stop_cpus + a wake IPI; trap64 and every lock spin check it), the
 *     report (reason, CPU, task, backtrace, pending oops/watchdog reports, the newest kernel-log records) is written
 *     straight into those sectors with the disk driver's own write op and polled completion (block_poll_only), header
 *     last, then the driver's flush.
 *   - a contained oops (kguard) or a watchdog report is kept in memory and written as a file by watchdogd within 10 s.
 *   - the next boot archives a pending pstore record as <dir>/crash-YYYYMMDD-HHMMSS.txt and names it in <dir>/LATEST
 *     ("file kind reason"), where Aurora finds it ("NexusOS restarted because of a problem"); <dir> is
 *     /var/log/nexus-crash on a root with /var/log (ext4 installs), else /nexus/crash.
 *   - all of it is on the root volume and root's (see "files" below): no program chooses what the kernel writes, or where.
 * User crashes: a process killed by a core-dumping signal (SEGV, BUS, ILL, FPE, ABRT, TRAP, SYS, QUIT, XCPU, XFSZ) gets
 * a text report <dir>/user/<name>-<pid>-<time>.txt (signal, fault address, registers, the faulting mapping and the
 * return addresses found on its stack mapped to file offsets, its memory map), at most 10 a minute and 200 per boot; it
 * is its user's, or root's when the program is not dumpable (what it had in its registers is nobody else's business);
 * with RLIMIT_CORE > 0 also an ELF core file "core.<pid>" in its working directory (NT_PRSTATUS, NT_PRPSINFO, NT_FILE,
 * a PT_LOAD per readable mapping, file-backed read-only mappings beyond their ELF header left out; Linux's default
 * coredump_filter), and the wait status gets WCOREDUMP. The core file is always a new file of the program's user (kernel.c
 * kernel_core_create). Boot option crashlog=off disables all of it. */
#define MOUNT_IMPLEMENTATION   /* vfs.h: fat32_* and disk_* here are the root volume's own, without the mount table */
#include "native.h"
#include "kdebug.h"
#include "swap.h"
#include "mount.h"
#include "../../kernel/string.h"
#include "../../kernel/vga.h"

bool boot_option(const char* word);
bool boot_value(const char* key, char* value, unsigned size);
void block_io_enable(bool on);
void block_io_barrier(void);              /* blockio.c */
void task_set_io_free(bool io_free);      /* process.c */
int disk_create_node(const char* path, uint32_t mode, uint32_t rdev, const char* target, fat32_file_t* out);
int disk_file_extents(fat32_file_t* file, const struct block_partition** part, int (*emit)(void* context, uint64_t offset, uint64_t sector, uint64_t sectors), void* context);
int space_map_line(struct address_space* space, uint64_t index, char* line, unsigned capacity);
struct address_space* space_current(void);
int space_map_line_at(struct address_space* space, uint64_t address, char* line, unsigned capacity);   /* kernel.c */
bool space_executable(struct address_space* space, uint64_t address);
void block_io_breathe(void);              /* blockio.c */
int disk_write_room(const fat32_file_t* file, struct memory_file* cache, uint64_t offset, uint64_t* count);   /* write_room.c */
bool disk_file_holes(const fat32_file_t* file);
fat32_file_t* kernel_file_disk(struct open_file* file);         /* kernel.c */
struct memory_file* kernel_file_memory(struct open_file* file);
extern uint64_t cpu_kstack_top[];

volatile bool crash_stop_cpus, block_poll_only;
volatile unsigned crash_cpu = ~0U;
volatile uint32_t kernel_taint;   /* /proc/sys/kernel/tainted */
static volatile unsigned parked_cpus;
void crash_park(void) {
    __atomic_add_fetch(&parked_cpus, 1, __ATOMIC_SEQ_CST);
    for (;;) __asm__ volatile("cli; hlt");
}

#define PSTORE_BYTES (128 * 1024U)
#define PSTORE_SECTORS (PSTORE_BYTES / 512U)
#define TEXT_BYTES (PSTORE_BYTES - 512U)
struct pstore_header { char magic[8]; uint32_t version, state; uint64_t sequence, realtime, uptime_ns; uint32_t length, crc; char kind[16]; char reason[128]; };
_Static_assert(sizeof(struct pstore_header) <= 512, "pstore header");
static struct { uint64_t offset, sector, sectors; } extents[16]; static unsigned extent_count;
static const struct block_partition* pstore_part;
static bool pstore_ready, archive_ready, disabled, posix_dir;
static char archive_dir[48] = "/nexus/crash";
static uint8_t* record;   /* PSTORE_BYTES: header sector + text, allocated by crashlog_boot (built at panic) */
static char pending[8192]; static unsigned pending_length; static char pending_kind[16]; static volatile int pending_lock;
static uint64_t sequence;
/* The header this boot wrote into pstore.bin's first sector (state 0 = armed, no record): the panic path reads that
 * sector back first and writes nothing unless it is still there, so a pstore.bin deleted, replaced or moved since boot
 * (its old sectors reused by another file) is never overwritten. */
#define ARMED_BYTES 40   /* magic, version, state, sequence, realtime, uptime_ns */
static struct pstore_header armed;

/* ---- text helpers ---- */
struct text { char* data; unsigned length, capacity; };
static void put_text(struct text* t, const char* s) { unsigned n = strlen(s); if (n > t->capacity - 1 - t->length) n = t->capacity - 1 - t->length; memcpy(t->data + t->length, s, n); t->length += n; t->data[t->length] = 0; }
static void put_number(struct text* t, uint64_t v) { char n[24]; number64(v, n); put_text(t, n); }
static void one_line(char* s) { for (; *s; s++) if ((uint8_t)*s < 32 || *s == 127) *s = '_'; }   /* names out of a program: no lines and no terminal codes of its own */
static void put_name(struct text* t, const char* s) { unsigned at = t->length; put_text(t, s); one_line(t->data + at); }
static void put_hex(struct text* t, uint64_t v) { char h[20]; h[0] = '0'; h[1] = 'x'; for (int i = 0; i < 16; i++) h[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 15]; h[18] = 0; put_text(t, h); }
static void two(char* out, unsigned v) { out[0] = (char)('0' + v / 10 % 10); out[1] = (char)('0' + v % 10); }
/* "YYYYMMDD-HHMMSS" (UTC) from Unix seconds. */
static void stamp(uint64_t seconds, char* out) {
    uint64_t days = seconds / 86400, rest = seconds % 86400;
    int64_t z = (int64_t)days + 719468, era = z / 146097; uint64_t doe = (uint64_t)(z - era * 146097);
    uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365; int64_t y = (int64_t)yoe + era * 400;
    uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153, d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) y++;
    char year[24], padded[5] = "0000"; number64((uint64_t)y, year); unsigned n = strlen(year);
    if (n <= 4) memcpy(padded + 4 - n, year, n); else memcpy(padded, year + n - 4, 4);
    memcpy(out, padded, 4); two(out + 4, (unsigned)m); two(out + 6, (unsigned)d); out[8] = '-';
    two(out + 9, (unsigned)(rest / 3600)); two(out + 11, (unsigned)(rest / 60 % 60)); two(out + 13, (unsigned)(rest % 60)); out[15] = 0;
}
static uint64_t now_seconds(void) { return kdebug_clock_ready ? native_realtime_ns() / 1000000000ULL : 0; }
static struct text* emit_target;
static void emit_into(const char* s) { if (emit_target) put_text(emit_target, s); }
static void header_lines(struct text* t, const char* kind, const char* reason) {
    char when[20]; stamp(now_seconds(), when);
    put_text(t, "NexusOS crash report\nkind: "); put_text(t, kind); put_text(t, "\nreason: "); put_text(t, reason);
    put_text(t, "\ntime: "); put_text(t, when); put_text(t, " UTC\nuptime_s: "); put_number(t, kdebug_clock_ready ? native_clock_ns() / 1000000000ULL : 0);
    put_text(t, "\ncpu: "); put_number(t, cpu_self()->index); put_text(t, " of "); put_number(t, cpu_count);
    put_text(t, "\npid: "); put_number(t, task_pid()); put_text(t, " tid: "); put_number(t, task_tid());
#ifdef NEXUS_DEBUG_KERNEL
    put_text(t, "\nkernel: debug build");
#endif
    put_text(t, "\n");
}
static void registers_text(struct text* t, const struct registers* r, uint64_t cr2) {
    static const char* const names[] = {"rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "rsp", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "rip", "flags"};
    const uint64_t values[] = {r->rax, r->rbx, r->rcx, r->rdx, r->rsi, r->rdi, r->rbp, r->rsp, r->r8, r->r9, r->r10, r->r11, r->r12, r->r13, r->r14, r->r15, r->rip, r->flags};
    put_text(t, "registers:");
    for (unsigned i = 0; i < 18; i++) { put_text(t, i % 4 ? " " : "\n  "); put_text(t, names[i]); put_text(t, "="); put_hex(t, values[i]); }
    put_text(t, "\nvector: "); put_number(t, r->vector); put_text(t, " error: "); put_hex(t, r->error);
    put_text(t, " cr2: "); put_hex(t, cr2); put_text(t, "\n");
}
static uint64_t stack_top_for(uint64_t rsp) { uint64_t top = cpu_kstack_top[cpu_self()->index]; return rsp < top && top - rsp <= 17 * 4096ULL ? top : 0; }

/* ---- pending reports (oops / watchdog): any context, no allocation, no I/O ---- */
static int severity(const char* kind) {   /* reports collected between two flushes go into one file named after the worst */
    return !strcmp(kind, "oops") ? 5 : !strcmp(kind, "softlockup") ? 4 : !strcmp(kind, "hungtask") ? 3 : !strcmp(kind, "lockwait") ? 2 : 1;
}
static void pending_set(const char* kind, const char* text) {
    int free = 0;
    if (!__atomic_compare_exchange_n(&pending_lock, &free, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    unsigned n = strlen(text);
    if (pending_length && pending_length + n + 2 < sizeof(pending)) {   /* append to an unflushed one */
        pending[pending_length++] = '\n';
        if (severity(kind) > severity(pending_kind)) { strncpy(pending_kind, kind, sizeof(pending_kind) - 1); pending_kind[sizeof(pending_kind) - 1] = 0; }
    }
    else { pending_length = 0; strncpy(pending_kind, kind, sizeof(pending_kind) - 1); pending_kind[sizeof(pending_kind) - 1] = 0; }
    if (n > sizeof(pending) - 1 - pending_length) n = sizeof(pending) - 1 - pending_length;
    memcpy(pending + pending_length, text, n); pending_length += n; pending[pending_length] = 0;
    __atomic_store_n(&pending_lock, 0, __ATOMIC_RELEASE);
}
/* /proc/sys/kernel/nexus_crash_dir (procext.c): where this boot archives reports (Aurora's notices), empty when off */
const char* crashlog_archive_dir(void) { return archive_ready && !disabled ? archive_dir : ""; }
void crashlog_event(const char* kind, const char* text) {
    __atomic_or_fetch(&kernel_taint, !strcmp(kind, "softlockup") ? TAINT_SOFTLOCKUP : TAINT_WARN, __ATOMIC_RELAXED);
    if (disabled) return;
    static char buffer[6144]; static volatile int busy; int free = 0;
    if (!__atomic_compare_exchange_n(&busy, &free, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    struct text t = {buffer, 0, sizeof(buffer)}; buffer[0] = 0;
    header_lines(&t, kind, "watchdog report"); put_text(&t, "\n"); put_text(&t, text);
    pending_set(kind, buffer);
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
}
void crashlog_oops(const char* what, const struct registers* r) {
    __atomic_or_fetch(&kernel_taint, TAINT_DIE, __ATOMIC_RELAXED);
    if (disabled) return;
    static char buffer[7168]; static volatile int busy; int free = 0;
    if (!__atomic_compare_exchange_n(&busy, &free, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    struct text t = {buffer, 0, sizeof(buffer)}; buffer[0] = 0;
    header_lines(&t, "oops", what);
    if (r) {
        char symbol[112]; ksym_format(r->rip, symbol, sizeof(symbol));
        uint64_t cr2; __asm__ volatile("mov %%cr2,%0" : "=r"(cr2));
        put_text(&t, "rip: "); put_text(&t, symbol); put_text(&t, "\n"); registers_text(&t, r, cr2);
        emit_target = &t; kdebug_backtrace("  ", r->rbp, r->rsp, stack_top_for(r->rsp), emit_into); emit_target = NULL;
        /* stab3 r2: on the console too (a fuzz disk has no crash log; trinity's contained oopses came without a trace) */
        vga_print("[64] CRASHLOG oops at "); vga_print(symbol); vga_print("\n");
        kdebug_backtrace("[64]   ", r->rbp, r->rsp, stack_top_for(r->rsp), NULL);
    }
    put_text(&t, "\nkernel log (newest records):\n");
    t.length += kmsg_tail_text(buffer + t.length, t.capacity - 1 - t.length); buffer[t.length] = 0;
    pending_set("oops", buffer);
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
}

/* ---- files ---- */
/* ext4: everything here is root's, not the user's the kernel's own tasks run as. Directories are 0755, reports 0600 (kernel
 * addresses, like dmesg_restrict), LATEST is readable (Aurora's notice). What is there already may be somebody else's
 * (earlier kernels made all of it the desktop user's): a directory becomes root's before anybody runs, LATEST and pstore.bin
 * are replaced unless they are plain files of root's under this one name, and a report is always a new file. */
static bool root_file(const char* path, fat32_file_t* file) {
    return fat32_lookup(path, file) && !file->is_dir && !file->native_kind && (!disk_posix() || (!file->uid && file->nlink == 1 && !(file->mode & 022)));
}
static int write_new(const char* path, const char* data, uint64_t length, uint32_t mode, uint32_t uid, uint32_t gid) {   /* -17: the name is taken */
    fat32_file_t file; int error = disk_posix() ? ext4_create(path, 0100000U | mode, uid, gid, 0, NULL, &file) : disk_create_node(path, 0100000U | mode, 0, NULL, &file);
    return error ? error : !length || fat32_write_file(&file, 0, length, data) >= 0 ? 0 : -5;
}
static bool write_own(const char* path, const char* data, uint64_t length, uint32_t mode) {   /* LATEST, pstore.bin: at boot, nobody has them open */
    fat32_file_t file;
    if (root_file(path, &file)) return fat32_truncate_file(&file, 0) >= 0 && (!length || fat32_write_file(&file, 0, length, data) >= 0);
    if (fat32_lookup(path, &file) && fat32_remove_path(path) < 0) return false;
    return !write_new(path, data, length, mode, 0, 0);
}
static bool root_dir(const char* path) {
    fat32_file_t d;
    if (fat32_lookup(path, &d)) {
        if (d.is_dir && (!disk_posix() || (!d.uid && !(d.mode & 022)))) return true;
        vga_print("[64] CRASHLOG "); vga_print(path); vga_print(" was not root's directory\n");
        struct ext4_attr attr = {.valid = EXT4_ATTR_MODE | EXT4_ATTR_UID | EXT4_ATTR_GID, .mode = 0755};
        if (d.is_dir) return !ext4_setattr(&d, &attr);
        if (fat32_remove_path(path) < 0) return false;
    }
    return !(disk_posix() ? ext4_create(path, 0040755, 0, 0, 0, NULL, &d) : disk_create_node(path, 0040755, 0, NULL, &d));
}
static bool archive(const char* prefix, const char* kind, const char* reason, const char* text, uint64_t length, uint64_t when, bool latest) {
    char name[96], path[160], stampbuf[20]; stamp(when, stampbuf);
    strcpy(name, archive_dir); strcat(name, "/"); strcat(name, prefix); strcat(name, "-"); strcat(name, stampbuf);
    int error = -17;
    for (unsigned n = 0; error == -17 && n < 100; n++) {
        strcpy(path, name); if (n) { char number[24]; number64(n, number); strcat(path, "-"); strcat(path, number); }
        strcat(path, ".txt"); error = write_new(path, text, length, 0600, 0, 0);
    }
    if (error) { vga_print("[64] CRASHLOG could not write "); vga_print(path); vga_print("\n"); return false; }
    vga_print("[64] CRASHLOG saved "); vga_print(path); vga_print(" ("); vga_print(kind); vga_print(")\n");
    if (latest) {
        char line[320]; const char* leaf = path + strlen(archive_dir) + 1;
        strcpy(line, leaf); strcat(line, " "); strcat(line, kind); strcat(line, " ");
        unsigned n = strlen(line); unsigned r = strlen(reason); if (r > sizeof(line) - n - 2) r = sizeof(line) - n - 2;
        memcpy(line + n, reason, r); line[n + r] = 0; one_line(line); strcat(line, "\n");
        char latest_path[96]; strcpy(latest_path, archive_dir); strcat(latest_path, "/LATEST");
        if (!write_own(latest_path, line, strlen(line), 0644)) { vga_print("[64] CRASHLOG could not write "); vga_print(latest_path); vga_print("\n"); }
    }
    return true;
}
void crashlog_flush(void) {
    if (!pending_length || disabled || !archive_ready || fat32_is_readonly()) return;
    static char copy[sizeof(pending)]; char kind[16]; unsigned length;
    int free = 0; if (!__atomic_compare_exchange_n(&pending_lock, &free, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    memcpy(copy, pending, pending_length); length = pending_length; strcpy(kind, pending_kind); pending_length = 0;
    __atomic_store_n(&pending_lock, 0, __ATOMIC_RELEASE);
    kernel_lock_acquire(); block_io_barrier();   /* filesystem writes: not beside another task's disk wait (blockio.c) */
    archive(kind, kind, "reported while running", copy, length, now_seconds(), false);
    kernel_lock_release();
}

/* ---- pstore mapping (boot) ---- */
static int extent_emit(void* context, uint64_t offset, uint64_t sector, uint64_t sectors) {
    (void)context;
    if (extent_count == 16) return -27;
    extents[extent_count].offset = offset; extents[extent_count].sector = sector; extents[extent_count].sectors = sectors; extent_count++;
    return 0;
}
static bool sector_of(uint64_t index, uint64_t* sector) {   /* 512-byte sector `index` of the file -> partition sector */
    for (unsigned i = 0; i < extent_count; i++) {
        uint64_t first = extents[i].offset / 512;
        if (index >= first && index < first + extents[i].sectors) { *sector = extents[i].sector + index - first; return true; }
    }
    return false;
}
static bool pstore_io(uint64_t index, uint32_t count, void* buffer, bool write, bool raw) {
    for (uint32_t k = 0; k < count; k++) {
        uint64_t sector; if (!sector_of(index + k, &sector)) return false;
        uint8_t* data = (uint8_t*)buffer + (uint64_t)k * 512;
        if (!raw) { if ((write ? block_part_write(pstore_part, sector, 1, data) : block_part_read(pstore_part, sector, 1, data)) < 0) return false; continue; }
        /* panic time: the driver's own op, no barrier/sleep (block_poll_only), 512-byte logical blocks only */
        struct block_device* dev = pstore_part->dev;
        if (dev->block_size != 512) return false;
        if ((write ? dev->ops->write(dev, pstore_part->start + sector, 1, data) : dev->ops->read(dev, pstore_part->start + sector, 1, data)) < 0) return false;
    }
    return true;
}
void crashlog_boot(void) {
    char value[8];
    disabled = boot_value("crashlog", value, sizeof(value)) && !strcmp(value, "off");
    fat32_file_t root, log, crashdir;
    if (disabled || !fat32_lookup("", &root) || fat32_is_readonly()) return;
    /* opt in: only a disk with /nexus/crash keeps a crash log (installers / crashlog_tools.py enable); test and data
     * disks without it are never written */
    if (!fat32_lookup("/nexus/crash", &crashdir) || !crashdir.is_dir) { vga_print("[64] CRASHLOG off: no /nexus/crash on this disk\n"); return; }
    posix_dir = disk_posix() && !mount_path("/var/log/nexus-crash") && fat32_lookup("/var/log", &log) && log.is_dir;   /* (/var on a volume of its own: here) */
    if (posix_dir) { strcpy(archive_dir, "/var/log/nexus-crash"); }
    char users[80]; strcpy(users, archive_dir); strcat(users, "/user");
    if (!root_dir("/nexus/crash") || !root_dir(archive_dir) || !root_dir(users)) { vga_print("[64] CRASHLOG off: its directories cannot be made root's\n"); return; }
    archive_ready = true;
    fat32_file_t file; bool fresh = false;
    if (!record) record = (uint8_t*)arena_alloc(PSTORE_BYTES);   /* zeroed; kept for the panic path */
    if (!record) { vga_print("[64] CRASHLOG no memory for the panic record\n"); return; }
    if (!root_file("/nexus/crash/pstore.bin", &file) || file.size < PSTORE_BYTES) {
        if (!write_own("/nexus/crash/pstore.bin", (const char*)record, PSTORE_BYTES, 0600) || !root_file("/nexus/crash/pstore.bin", &file)) {
            vga_print("[64] CRASHLOG could not create /nexus/crash/pstore.bin\n"); return;
        }
        memory_file_writeback(true, 0, ~0ULL); fresh = true;
    }
    if (disk_posix() && (file.mode & 077)) { struct ext4_attr attr = {.valid = EXT4_ATTR_MODE, .mode = 0600}; ext4_setattr(&file, &attr); }   /* kernel addresses */
    extent_count = 0; pstore_part = NULL;
    uint64_t mapped = 0;
    if (disk_file_extents(&file, &pstore_part, extent_emit, NULL) < 0 || !pstore_part) { vga_print("[64] CRASHLOG pstore.bin: no sector map\n"); return; }
    for (unsigned i = 0; i < extent_count; i++) mapped += extents[i].sectors;
    if (mapped < PSTORE_SECTORS) { vga_print("[64] CRASHLOG pstore.bin: short sector map\n"); return; }
    pstore_ready = true;
    struct pstore_header* h = (struct pstore_header*)record;
    if (!fresh && pstore_io(0, 1, record, false, false) && !memcmp(h->magic, "NXPSTOR1", 8) && h->state == 1 && h->length <= TEXT_BYTES) {
        struct pstore_header saved = *h;
        if (pstore_io(1, (h->length + 511) / 512, record + 512, false, false) && block_crc32(record + 512, saved.length) == saved.crc) {
            char reason[129]; memcpy(reason, saved.reason, 128); reason[128] = 0;
            char kind[17]; memcpy(kind, saved.kind, 16); kind[16] = 0;
            vga_print("[64] CRASHLOG the previous boot ended in a "); vga_print(kind); vga_print(": "); vga_print(reason); vga_print("\n");
            archive("crash", kind, reason, (const char*)record + 512, saved.length, saved.realtime ? saved.realtime : now_seconds(), true);
        } else vga_print("[64] CRASHLOG pstore record damaged (checksum), discarded\n");
        memset(record, 0, 512); pstore_io(0, 1, record, true, false); block_flush_all();
        sequence = saved.sequence;
    }
    memset(&armed, 0, sizeof(armed)); memcpy(armed.magic, "NXPSTOR1", 8); armed.version = 1; armed.state = 0;
    armed.sequence = sequence; armed.realtime = now_seconds(); armed.uptime_ns = native_clock_ns() | 1;   /* this boot's mark */
    memset(record, 0, 512); memcpy(record, &armed, sizeof(armed));
    if (!pstore_io(0, 1, record, true, false)) { pstore_ready = false; vga_print("[64] CRASHLOG pstore.bin: header write failed\n"); return; }
    block_flush_all();
    memset(record, 0, PSTORE_BYTES);
    vga_print("[64] CRASHLOG ready: "); vga_print(archive_dir); vga_print(" (pstore /nexus/crash/pstore.bin)\n");
}

/* ---- panic ---- */
void crashlog_panic(const char* why, uint64_t rip, uint64_t rsp, uint64_t rbp) {
    static volatile int entered; int expected = 0;
    if (!__atomic_compare_exchange_n(&entered, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;   /* a panic in here */
    __asm__ volatile("cli");
    crash_cpu = cpu_self()->index; crash_stop_cpus = true;
    for (unsigned i = 0; i < cpu_count && i < MAX_CPUS; i++) if (i != cpu_self()->index && cpus[i].online) smp_send_ipi(i, VEC_WAKE);
    for (uint64_t spins = 0; parked_cpus + 1 < cpu_count && spins < 50000000ULL; spins++) __asm__ volatile("pause");   /* no clock needed (early panics) */
    if (!rsp) { __asm__ volatile("mov %%rbp,%0; mov %%rsp,%1" : "=r"(rbp), "=r"(rsp)); }
    vga_print("[64] CRASHLOG panic backtrace (CPU#"); char number[24]; number64(cpu_self()->index, number); vga_print(number); vga_print("):\n");
    kdebug_backtrace("[64]   ", rbp, rsp, stack_top_for(rsp), NULL);
    if (disabled || !pstore_ready || !record) { vga_print("[64] CRASHLOG no pstore on disk: the report is only on this console\n"); return; }
    block_poll_only = true; block_io_enable(false);
    if (!pstore_io(0, 1, record, false, true) || memcmp(record, &armed, ARMED_BYTES)) {   /* still this boot's pstore.bin? */
        vga_print("[64] CRASHLOG pstore.bin changed since boot (deleted or moved): the report is only on this console\n"); return;
    }
    struct text t = {(char*)record + 512, 0, TEXT_BYTES}; record[512] = 0;
    header_lines(&t, "panic", why);
    if (rip) { char symbol[112]; ksym_format(rip, symbol, sizeof(symbol)); put_text(&t, "rip: "); put_text(&t, symbol); put_text(&t, "\n"); }
    emit_target = &t; kdebug_backtrace("  ", rbp, rsp, stack_top_for(rsp), emit_into); emit_target = NULL;
    if (pending_length) { put_text(&t, "\nearlier reports of this boot:\n"); put_text(&t, pending); put_text(&t, "\n"); }
    put_text(&t, "\nkernel log (newest records):\n");
    t.length += kmsg_tail_text(t.data + t.length, t.capacity - 1 - t.length); t.data[t.length] = 0;
    put_text(&t, "[64] FAIL: "); put_text(&t, why); put_text(&t, "\n");
    struct pstore_header* h = (struct pstore_header*)record; memset(h, 0, 512);
    memcpy(h->magic, "NXPSTOR1", 8); h->version = 1; h->state = 1; h->sequence = sequence + 1;
    h->realtime = now_seconds(); h->uptime_ns = kdebug_clock_ready ? native_clock_ns() : 0; h->length = t.length; h->crc = block_crc32(record + 512, t.length);
    strcpy(h->kind, "panic"); strncpy(h->reason, why, sizeof(h->reason) - 1);
    bool ok = pstore_io(1, (t.length + 511) / 512, record + 512, true, true) && pstore_io(0, 1, record, true, true);
    if (ok && pstore_part->dev->ops->flush) ok = pstore_part->dev->ops->flush(pstore_part->dev) >= 0;
    vga_print(ok ? "[64] CRASHLOG panic record written to disk\n" : "[64] CRASHLOG panic record could not be written\n");
}

/* ---- user-space crash reports and core files ---- */
static bool core_signal(unsigned n) { return n == 3 || n == 4 || n == 5 || n == 6 || n == 7 || n == 8 || n == 11 || n == 24 || n == 25 || n == 31; }
static const char* signal_name(unsigned n) {
    switch (n) { case 3: return "SIGQUIT"; case 4: return "SIGILL"; case 5: return "SIGTRAP"; case 6: return "SIGABRT"; case 7: return "SIGBUS";
    case 8: return "SIGFPE"; case 11: return "SIGSEGV"; case 24: return "SIGXCPU"; case 25: return "SIGXFSZ"; case 31: return "SIGSYS"; default: return "signal"; }
}
struct mapping { uint64_t start, end, offset; char perms[5]; const char* path; };
static bool parse_map(char* line, struct mapping* m) {   /* "start-end perms offset dev inode   path" */
    char* p = line; uint64_t v[3] = {0, 0, 0};
    for (unsigned k = 0; k < 3; k++) {
        while (*p && *p != '-' && *p != ' ') { char c = *p++; v[k] = v[k] * 16 + (uint64_t)(c >= 'a' ? c - 'a' + 10 : c - '0'); }
        if (!*p) return false; p++;
        if (k == 1) { memcpy(m->perms, p, 4); m->perms[4] = 0; p += 5; }
    }
    m->start = v[0]; m->end = v[1]; m->offset = v[2];
    for (unsigned spaces = 0; *p && spaces < 2; p++) if (*p == ' ') { spaces++; while (p[1] == ' ') p++; }
    while (*p == ' ') p++;
    char* nl = p; while (*nl && *nl != '\n') nl++; *nl = 0;
    m->path = p; return true;
}
static void locate(struct text* t, uint64_t address) {
    char line[320]; struct mapping m; int n = space_map_line_at(space_current(), address, line, sizeof(line) - 1);
    if (n <= 0) return;
    line[n] = 0; if (!parse_map(line, &m)) return;
    put_text(t, " ("); put_name(t, m.path[0] ? m.path : "anonymous"); put_text(t, "+"); put_hex(t, address - m.start + m.offset); put_text(t, ")");
}
static unsigned write_core(struct registers* r, unsigned number, const char* comm);
unsigned crashlog_user_signal(struct registers* r, unsigned number, int code, uint64_t address) {
    if (disabled || !core_signal(number) || !r) return 0;
    unsigned core = task_resource_soft(4) ? 1 : 0;   /* RLIMIT_CORE */
    static uint64_t window_start; static unsigned window_count, boot_count;
    uint64_t now = native_clock_ns();
    if (now - window_start > 60000000000ULL) { window_start = now; window_count = 0; }
    const char* exe = task_executable(task_tid()); if (!exe) exe = "?";
    const char* leaf = exe; for (const char* p = exe; *p; p++) if (*p == '/' && p[1]) leaf = p + 1;
    char comm[40]; unsigned cut = strlen(leaf);
    if (cut > sizeof(comm) - 1) for (cut = sizeof(comm) - 1; cut && ((uint8_t)leaf[cut] & 0xC0) == 0x80;) cut--;   /* whole characters */
    memcpy(comm, leaf, cut); comm[cut] = 0; one_line(comm);
    for (char* p = comm; *p; p++) for (const char* bad = " \"*/:<>?\\|"; *bad; bad++) if (*p == *bad || (p == comm && (*p == '.' || *p == '-'))) *p = '_';
    vga_print("[64] CRASHLOG user crash pid="); char number_text[24]; number64(task_pid(), number_text); vga_print(number_text);
    vga_print(" "); vga_print(comm); vga_print(" "); vga_print(signal_name(number)); vga_print("\n");
    task_set_io_free(false); block_io_barrier();   /* the fatal signal may end an I/O-free call (kill, futex): files follow */
    unsigned result = core && task_is_dumpable(task_tid()) ? write_core(r, number, comm) : 0;
    if (!archive_ready || window_count >= 10 || boot_count >= 200) return result;
    window_count++; boot_count++;
    const unsigned capacity = 16384; char* buffer = (char*)arena_alloc(capacity); if (!buffer) return result;   /* (several programs may crash at once) */
    struct text t = {buffer, 0, capacity}; buffer[0] = 0;
    char when[20]; stamp(now_seconds(), when);
    put_text(&t, "NexusOS application crash report\nprocess: "); put_text(&t, comm); put_text(&t, "\nexecutable: "); put_name(&t, exe);
    put_text(&t, "\npid: "); put_number(&t, task_pid()); put_text(&t, " tid: "); put_number(&t, task_tid()); put_text(&t, " uid: "); put_number(&t, task_uid());
    put_text(&t, "\ntime: "); put_text(&t, when); put_text(&t, " UTC\nsignal: "); put_number(&t, number); put_text(&t, " ("); put_text(&t, signal_name(number));
    put_text(&t, ") code="); put_number(&t, (uint64_t)(int64_t)code); put_text(&t, " address="); put_hex(&t, address);
    put_text(&t, "\ncore file: "); put_text(&t, result ? "written (core.<pid> in the working directory)" : core ? "not written" : "off (RLIMIT_CORE 0)");
    put_text(&t, "\nrip: "); put_hex(&t, r->rip); locate(&t, r->rip); put_text(&t, "\n");
    registers_text(&t, r, r->vector == 14 ? address : 0);   /* CR2 itself may be another program's by now */
    put_text(&t, "stack (return addresses into executable mappings):\n");
    unsigned shown = 0;
    for (unsigned i = 0; i < 512 && shown < 24; i++) {
        if (!((i + 1) & 31)) { task_yield(); block_io_breathe(); }   /* a long list of mappings: the others' turn */
        uint64_t word; if (copy_from_user(&word, (const void*)(r->rsp + i * 8), 8)) break;
        if (word < 0x10000 || !space_executable(space_current(), word)) continue;
        put_text(&t, "  "); put_hex(&t, word); locate(&t, word); put_text(&t, "\n"); shown++;
    }
    put_text(&t, "memory map:\n");
    char line[320];
    for (uint64_t i = 0; i < 512; i++) { int n = space_map_line(space_current(), i, line, sizeof(line) - 1); if (n <= 0) break; line[n - 1] = 0; put_text(&t, "  "); put_name(&t, line); put_text(&t, "\n"); }
    char path[200], pid_text[24]; number64(task_pid(), pid_text);   /* (root's directory, made at boot) */
    strcpy(path, archive_dir); strcat(path, "/user/"); strcat(path, comm); strcat(path, "-"); strcat(path, pid_text); strcat(path, "-"); strcat(path, when); strcat(path, ".txt");
    struct credentials* c = credentials_current(); bool own = task_is_dumpable(task_tid());
    if (!write_new(path, buffer, t.length, 0600, own ? credentials_kernel_id(c, false, 3) : 0, own ? credentials_kernel_id(c, true, 3) : 0)) { vga_print("[64] CRASHLOG saved "); vga_print(path); vga_print("\n"); }
    arena_free((uint64_t)buffer, capacity);
    return result;
}
/* ---- ELF core file (Linux layout: gdb/eu-stack read it) ----
 * Written as Linux do_coredump does it: into a new file (kernel_core_create), through the page cache as write(2) would, with
 * holes where the program never touched a page. RLIMIT_CORE counts what is really written, RLIMIT_FSIZE and a full disk end
 * it, and so does SIGKILL; between two pieces everybody else has the kernel and the disk. */
struct core_file { struct memory_file* cache; fat32_file_t* disk; uint64_t limit, written; };
static bool core_stopped(void) { return task_exiting() || signals_pending_set(signals_current(), 1ULL << 8); }
static bool core_put(struct core_file* c, uint64_t at, const void* data, uint64_t count) {
    uint64_t room = count;
    if (core_stopped() || count > c->limit - c->written || at + count > task_file_size_limit() || (c->cache->seals & 28)) return false;
    if (c->disk && (at + count > disk_file_max_size(c->disk) || disk_write_room(c->disk, c->cache, at, &room) || room < count)) return false;
    for (uint64_t done = 0; done < count;) {
        uint64_t to = at + done, part = 4096 - (to & 4095); if (part > count - done) part = count - done;
        if (c->disk && memory_file_dirty_total() > memory_total_pages() / 10) memory_file_writeback(false, 0, 1 << 20);
        if (memory_pressure()) reclaim_wake();
        uint64_t frame = memory_file_page(c->cache, to / 4096, true);
        for (unsigned attempt = 0; !frame && !memory_file_read_failed() && !core_stopped() && attempt < 64; attempt++) {
            if (!reclaim_direct(1) && reclaim_oom_hopeless()) break;
            frame = memory_file_page(c->cache, to / 4096, true);
        }
        if (!frame) return false;
        memcpy((uint8_t*)phys_to_virt(frame) + (to & 4095), (const uint8_t*)data + done, part);
        if (to + part > c->cache->size) c->cache->size = to + part;
        memory_file_dirty(c->cache, to / 4096); done += part;
    }
    c->written += count;
    return !c->disk || !mount_write_through(c->disk) || !memory_file_sync(c->cache, at, at + count);
}
struct elf64_header { uint8_t ident[16]; uint16_t type, machine; uint32_t version; uint64_t entry, phoff, shoff; uint32_t flags; uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx; };
struct elf64_phdr { uint32_t type, flags; uint64_t offset, vaddr, paddr, filesz, memsz, align; };
static unsigned write_core(struct registers* r, unsigned number, const char* comm) {
    uint64_t limit = task_resource_soft(4), phnum = 1, notes_size = 0;
    if (limit < 4096) return 0;   /* Linux min_coredump */
    struct core_work { struct mapping maps[256]; char map_text[256][200]; uint8_t notes[16384], file_note[8192], page[4096]; struct elf64_phdr ph[257]; };
    struct core_work* w = (struct core_work*)arena_alloc(sizeof(struct core_work)); if (!w) return 0;
    struct mapping* maps = w->maps; char (*map_text)[200] = w->map_text; unsigned count = 0;
    for (uint64_t i = 0; i < 256; i++) {
        int n = space_map_line(space_current(), i, map_text[count], sizeof(map_text[0]) - 1); if (n <= 0) break; map_text[count][n] = 0;
        if (parse_map(map_text[count], &maps[count])) count++;
    }
    /* notes: PRSTATUS (336), PRPSINFO (136), FILE */
    uint8_t* notes = w->notes; const uint64_t notes_capacity = sizeof(w->notes); uint64_t at = 0;
    #define NOTE(type_, desc_, size_) do { uint32_t h3[3] = {5, (uint32_t)(size_), (uint32_t)(type_)}; if (at + 12 + 8 + ((size_) + 3) / 4 * 4 > notes_capacity) break; \
        memcpy(notes + at, h3, 12); memcpy(notes + at + 12, "CORE\0\0\0", 8); memcpy(notes + at + 20, (desc_), (size_)); \
        memset(notes + at + 20 + (size_), 0, ((size_) + 3) / 4 * 4 - (size_)); at += 20 + ((size_) + 3) / 4 * 4; } while (0)
    uint8_t prstatus[336]; memset(prstatus, 0, sizeof(prstatus));
    int32_t si[3] = {(int32_t)number, 0, 0}; memcpy(prstatus, si, 12); uint16_t cursig = (uint16_t)number; memcpy(prstatus + 12, &cursig, 2);
    int32_t ids[4] = {(int32_t)task_tid(), (int32_t)task_parent_pid(), (int32_t)task_pid(), (int32_t)task_pid()}; memcpy(prstatus + 32, ids, 16);
    struct cpu* c = cpu_self();
    uint64_t regs[27] = {r->r15, r->r14, r->r13, r->r12, r->rbp, r->rbx, r->r11, r->r10, r->r9, r->r8, r->rax, r->rcx, r->rdx, r->rsi, r->rdi,
                         r->rax, r->rip, r->cs, r->flags, r->rsp, r->ss, c->loaded_fs, c->loaded_gs, 0, 0, 0, 0};
    memcpy(prstatus + 112, regs, sizeof(regs));
    NOTE(1, prstatus, 336);
    uint8_t psinfo[136]; memset(psinfo, 0, sizeof(psinfo)); psinfo[1] = 'R';
    uint32_t uid = task_uid(), gid = task_gid(); memcpy(psinfo + 16, &uid, 4); memcpy(psinfo + 20, &gid, 4);
    int32_t pids[4] = {(int32_t)task_pid(), (int32_t)task_parent_pid(), (int32_t)task_pid(), (int32_t)task_pid()}; memcpy(psinfo + 24, pids, 16);
    strncpy((char*)psinfo + 40, comm, 15); strncpy((char*)psinfo + 56, comm, 79);
    NOTE(3, psinfo, 136);
    uint8_t* file_note = w->file_note; uint64_t files = 0, fn = 16, names = 0;
    for (unsigned i = 0; i < count; i++) if (maps[i].path[0] == '/') files++;
    uint64_t name_at = 16 + files * 24; uint64_t head[2] = {files, 4096}; memcpy(file_note, head, 16);
    for (unsigned i = 0; i < count && name_at < sizeof(w->file_note) - 256; i++) {
        if (maps[i].path[0] != '/') continue;
        uint64_t entry[3] = {maps[i].start, maps[i].end, maps[i].offset / 4096}; memcpy(file_note + fn, entry, 24); fn += 24;
        unsigned len = strlen(maps[i].path) + 1; memcpy(file_note + name_at, maps[i].path, len); name_at += len; names++;
    }
    if (names == files) NOTE(0x46494c45, file_note, name_at);
    notes_size = at;
    /* program headers: PT_NOTE + one PT_LOAD per readable mapping */
    struct elf64_phdr* ph = w->ph; uint64_t offset;
    phnum = 1;
    for (unsigned i = 0; i < count && phnum < 257; i++) {
        if (maps[i].perms[0] != 'r') continue;
        bool file_ro = maps[i].path[0] == '/' && maps[i].perms[1] != 'w';
        uint64_t size = maps[i].end - maps[i].start;
        uint64_t dump = file_ro ? (maps[i].offset == 0 ? 4096 : 0) : size;   /* coredump_filter 0x33: ELF headers of file mappings */
        if (space_dump_skips(space_current(), maps[i].start)) dump = 0;
        ph[phnum] = (struct elf64_phdr){1, (uint32_t)((maps[i].perms[0] == 'r' ? 4 : 0) | (maps[i].perms[1] == 'w' ? 2 : 0) | (maps[i].perms[2] == 'x' ? 1 : 0)),
                                        0, maps[i].start, 0, dump, size, 4096};
        phnum++;
    }
    offset = sizeof(struct elf64_header) + phnum * sizeof(struct elf64_phdr);
    ph[0] = (struct elf64_phdr){4, 0, offset, 0, 0, notes_size, 0, 4};
    offset = (offset + notes_size + 4095) & ~4095ULL;
    for (unsigned i = 1; i < phnum; i++) { ph[i].offset = offset; offset += ph[i].filesz; }
    struct elf64_header eh; memset(&eh, 0, sizeof(eh));
    memcpy(eh.ident, "\x7f" "ELF", 4); eh.ident[4] = 2; eh.ident[5] = 1; eh.ident[6] = 1;
    eh.type = 4; eh.machine = 62; eh.version = 1; eh.phoff = sizeof(eh); eh.ehsize = sizeof(eh); eh.phentsize = sizeof(struct elf64_phdr); eh.phnum = (uint16_t)phnum;
    char name[32], pid_text[24]; number64(task_pid(), pid_text); strcpy(name, "core."); strcat(name, pid_text);
    struct open_file* f = kernel_core_create(name);
    if (!f) { vga_print("[64] CRASHLOG no core: "); vga_print(name); vga_print(" cannot be created in the working directory\n"); arena_free((uint64_t)w, sizeof(struct core_work)); return 0; }
    struct core_file out = {kernel_file_memory(f), kernel_file_disk(f), limit, 0};
    struct address_space* space = space_current(); bool holes = !out.disk || disk_file_holes(out.disk); unsigned pages = 0;
    bool whole = core_put(&out, 0, &eh, sizeof(eh)) && core_put(&out, sizeof(eh), ph, phnum * sizeof(struct elf64_phdr)) && core_put(&out, ph[0].offset, notes, notes_size);
    for (unsigned i = 1; i < phnum; i++)
        for (uint64_t at = ph[i].vaddr, end = at + ph[i].filesz; whole && at < end; at += 4096) {
            if (!(++pages & 15)) { task_yield(); block_io_breathe(); }   /* 64 KiB: the others' turn */
            if (holes && (at = space_next_page(space, at, end)) >= end) break;
            if (space_read(space, at, w->page, 4096) != 4096) { if (holes) continue; memset(w->page, 0, 4096); }   /* (FAT has no holes: zeros) */
            whole = core_put(&out, ph[i].offset + (at - ph[i].vaddr), w->page, 4096);
        }
    if (whole && offset > out.cache->size && offset <= task_file_size_limit()) fd_resize(f, offset);   /* it may end in a hole */
    vga_print("[64] CRASHLOG core file "); vga_print(fd_internal_path(f)); vga_print(whole ? "\n" : " (cut short)\n");
    fd_unpin(f); arena_free((uint64_t)w, sizeof(struct core_work));
    return 0x80;   /* also when it was cut short, as Linux */
}

/* ---- /proc/sysrq-trigger (procext.c, root): Linux's magic SysRq keys that make sense here ---- */
int64_t crashlog_sysrq(char key) {
    static char text[16384];
    switch (key) {
    case 'c': panic("sysrq triggered crash");   /* the documented way to test the crash log */
    case 't': case 'w':   /* every task / the blocked (D) ones */
        task_dump_all(text, sizeof(text)); vga_print("[64] SYSRQ show tasks:\n");
        for (char* line = text; *line;) {
            char* end = line; while (*end && *end != '\n') end++;
            char saved = *end; *end = 0;
            if (key == 't' || strstr(line, "state=D")) { vga_print(line); vga_print("\n"); }
            *end = saved; line = saved ? end + 1 : end;
        }
        return 0;
    case 'l': kdebug_backtrace_here("[64] SYSRQ "); return 0;
    case 's': memory_file_writeback(true, 0, ~0ULL); block_flush_all(); vga_print("[64] SYSRQ emergency sync done\n"); return 0;
    default: return -22;
    }
}

/* ---- test triggers (boot option stab.probe) ---- */
#ifdef NEXUS_DEBUG_KERNEL
static volatile int probe_lock_a, probe_lock_b;
#endif
static uint8_t probe_channel;
int64_t stab_probe(uint64_t call, uint64_t a1, uint64_t a2) {
    (void)a2;
    static int armed = -1; if (armed < 0) armed = boot_option("stab.probe");
    if (!armed) return -38;
    switch (call) {
    case 0x6B10: {   /* soft lockup: a1 seconds in the kernel without a scheduler pass (big lock held, interrupts open) */
        uint64_t until = native_clock_ns() + a1 * 1000000000ULL;
        while (native_clock_ns() < until) __asm__ volatile("sti; pause; cli" ::: "memory");
        return 0;
    }
    case 0x6B11: task_sleep_uninterruptible(&probe_channel, native_clock_ns() + a1 * 1000000000ULL); return 0;   /* hung task */
    case 0x6B12: panic("stab.probe: test panic (crash log)");
    case 0x6B13: { volatile int* nothing = (volatile int*)(uintptr_t)a1; *nothing = 1; return 0; }   /* oops (kguard contains it) */
#ifdef NEXUS_DEBUG_KERNEL
    case 0x6B14:   /* lockdep: A->B then B->A */
        spin_acquire(&probe_lock_a); spin_acquire(&probe_lock_b); spin_release(&probe_lock_b); spin_release(&probe_lock_a);
        spin_acquire(&probe_lock_b); spin_acquire(&probe_lock_a); spin_release(&probe_lock_a); spin_release(&probe_lock_b);
        return 0;
    case 0x6B15: { uint64_t p = page_alloc(); page_free(p); page_free(p); return 0; }   /* double free (panics) */
    case 0x6B16: {   /* use-after-free write on a page, then cycle the quarantine so it is checked */
        uint64_t p = page_alloc(); page_free(p); ((volatile uint8_t*)p)[100] = 0x42;
        for (unsigned i = 0; i < 1100; i++) { uint64_t q = page_alloc(); if (q) page_free(q); }
        return 0;
    }
    case 0x6B17: {   /* slab: write past the end, double free, use after free */
        void* keep = kalloc(40); uint8_t* o = kalloc(40); if (!o || !keep) return -12;   /* keep: the page stays a slab page */
        o[64] = 1; kfree(o, 40); kfree(o, 40);
        uint8_t* u = kalloc(40); if (!u) return -12;
        kfree(u, 40); u[3] = 7;
        for (unsigned i = 0; i < 300; i++) { void* x = kalloc(40); if (x) kfree(x, 40); }
        kfree(keep, 40);
        return 0;
    }
    case 0x6B18: {   /* leaks: an object and a page nobody points to */
        static uint64_t hidden[2];
        if (a1 == 1) { if (hidden[0]) kfree((void*)~hidden[0], 100); if (hidden[1]) page_free(~hidden[1]); hidden[0] = hidden[1] = 0; return 0; }   /* give them back */
        hidden[0] = ~(uint64_t)kalloc(100); hidden[1] = ~page_alloc();
        return 0;
    }
    case 0x6B19:   /* sleeping with a spinlock held */
        spin_acquire(&probe_lock_a); task_yield(); spin_release(&probe_lock_a); return 0;
#endif
    default: return -38;
    }
}
