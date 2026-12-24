/* Host simulator for arch/x86_64/usbstorage.c and scsi.c: one USB disk behind a simulated controller, with Bulk-Only
 * Transport and with UAS (streams; without them READ/WRITE READY units). Checks besides ordinary I/O:
 *   - a disk that stops answering: the request sleeps instead of spinning, ends with an error after two time-outs (after
 *     one when the reset is not answered either), the unit is offline, and nothing is queued on the caller's buffer when
 *     the request returns;
 *   - a disk that leaves in the middle of a transfer: the request fails soon, no memory is given back while a transfer
 *     points into it, freed memory stays untouched, all memory comes back;
 *   - wrong answers (signature, tag, residue, stall, phase error, impossible capacity), a card reader, and 2500 disks
 *     that answer with random bytes, behind random descriptors.
 * Run by tests/test_usbclass_sim.py (usbstor). */
#define NEXUS_HOST_TEST 1
#include "../arch/x86_64/usb.h"
#include "../arch/x86_64/scsi.h"
#include "../kernel/string.h"
#include "../kernel/vga.h"
#undef NULL
#include <stdio.h>
#include <stdlib.h>
#undef NDEBUG
#include <assert.h>

#define SECOND 1000000000ULL
#define TICK 4000000ULL
#define BLOCKS 4096u
static uint64_t now = SECOND;
static uint64_t seed = 0x9E3779B97F4A7C15ULL;
static uint32_t rnd(uint32_t below) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return (uint32_t)(seed >> 20) % below; }

/* ---- transfers queued on the controller, and memory that must not be freed or written behind their back ---- */
struct td { struct usb_bulk* pipe; unsigned stream; struct usb_bulk_transfer* t; uint8_t* buffer; uint32_t length; };
static struct td tds[8]; static unsigned td_count;
static struct { uint8_t *raw, *at; uint64_t bytes; bool live; } memory[64]; static unsigned memories;
uint64_t storage_alloc(uint64_t bytes) {
    assert(memories < 64); uint8_t* raw = malloc(bytes + 4096); assert(raw);
    uint8_t* at = (uint8_t*)(((uint64_t)(uintptr_t)raw + 4095) & ~4095ULL); memset(at, 0xCC, bytes);
    memory[memories].raw = raw; memory[memories].at = at; memory[memories].bytes = bytes; memory[memories++].live = true;
    return (uint64_t)(uintptr_t)at;
}
uint64_t storage_dma32_alloc(uint64_t bytes) { return storage_alloc(bytes); }
void storage_free(uint64_t address, uint64_t bytes) {
    unsigned i = 0; while (i < memories && (!memory[i].live || (uint64_t)(uintptr_t)memory[i].at != address)) i++;
    assert(i < memories && memory[i].bytes == bytes);
    for (unsigned k = 0; k < td_count; k++) {
        uint64_t b = (uint64_t)(uintptr_t)tds[k].buffer, t = (uint64_t)(uintptr_t)tds[k].t;
        assert(b + tds[k].length <= address || b >= address + bytes); assert(t + sizeof(*tds[k].t) <= address || t >= address + bytes);
    }
    memset(memory[i].at, 0xDD, bytes); memory[i].live = false;
}
static void memory_end(void) {
    for (unsigned i = 0; i < memories; i++) {
        assert(!memory[i].live);
        for (uint64_t k = 0; k < memory[i].bytes; k++) assert(memory[i].at[k] == 0xDD);
        free(memory[i].raw);
    }
    memories = 0;
}

/* ---- the kernel around the driver ---- */
static struct cpu sim_cpu;
#define cpu_self() (&sim_cpu)
static struct usb_device dev; static bool attached, in_worker, kicked, direct, loud; static uint64_t unplug_at, slept;
static void device_step(void); static void unplug(void);
static void advance(uint64_t ns) { now += ns; device_step(); }
uint64_t native_clock_ns(void) { return now += 500; }
uint64_t block_ticks(void) { return now; }
volatile bool block_poll_only;
bool boot_option(const char* word) { (void)word; return false; }
void vga_print(const char* text) { if (loud) fputs(text, stdout); }
void uint_to_str(uint32_t value, char* buffer) { sprintf(buffer, "%u", value); }
void usb_log_device(const struct usb_device* device, const char* what) { assert(device == &dev); if (loud) printf("  [usb] %s\n", what); }
bool usb_in_worker(void) { return in_worker; }
void usb_worker_kick(void) { kicked = true; }
void usb_sleep(uint64_t ns) { assert(in_worker); advance(ns ? ns : 1000000); }
void usb_drive(void) {
    assert(!in_worker); advance(2000);
    if (attached && unplug_at && now >= unplug_at) { unplug(); return; }
    if (attached && kicked) { kicked = false; in_worker = true; usbstorage_service(); in_worker = false; }
}
bool block_io_sleep(void) { assert(!in_worker); if (!sim_cpu.task) return false; slept += TICK; advance(TICK); return true; }
void block_io_completed(void) {}
bool block_io_defer(void) { return false; }
bool block_dma_direct(const void* buffer, uint64_t bytes, uint64_t limit) { (void)buffer; (void)bytes; (void)limit; return direct; }
static struct block_device *disks[8], *left_over[16]; static unsigned disk_count, left_count;
int block_hot_add(struct block_device* d) { assert(disk_count < 8); d->references = 1; strcpy(d->linux_name, "sda"); disks[disk_count++] = d; return 0; }
void block_get(struct block_device* d) { d->references++; }
void block_put(struct block_device* d) { assert(d->references); if (!--d->references) { assert(d->removed && d->late_release && left_count < 16); left_over[left_count++] = d; } }
void block_hot_remove(struct block_device* d) {
    unsigned i = 0; while (i < disk_count && disks[i] != d) i++;
    assert(i < disk_count); disks[i] = disks[--disk_count]; d->removed = true; block_put(d);
}
static void reap(void) { while (left_count) { struct block_device* d = left_over[--left_count]; assert(!d->references); d->extra->release(d); } }   /* block_reap */

/* ---- the controller ---- */
static void complete(struct td* d, unsigned code, uint32_t actual) {
    struct td done = *d; *d = tds[--td_count];
    if (code != 1 && code != 13 && code != 26) done.pipe->halted = true;
    done.t->code = (uint8_t)code; done.t->actual = actual; done.t->done = true;
}
static unsigned cancel(struct usb_bulk* pipe) {
    unsigned n = 0;
    for (unsigned i = 0; i < td_count; ) if (!pipe || tds[i].pipe == pipe) { complete(&tds[i], 26, 0); n++; } else i++;
    return n;
}
static struct td* queued(uint8_t address) { for (unsigned i = 0; i < td_count; i++) if (tds[i].pipe->address == address) return &tds[i]; return NULL; }
uint64_t xhci_dma_limit(const struct xhci* hc) { (void)hc; return ~0ULL; }
bool xhci_streams_supported(const struct xhci* hc) { (void)hc; return true; }
bool xhci_bulk_init(struct usb_bulk* bulk, bool streams) { bulk->streams = streams ? USB_BULK_STREAMS : 0; bulk->configured = bulk->halted = false; return true; }
bool xhci_bulk_configure(struct usb_device* device) { for (unsigned i = 0; i < device->bulk_count; i++) device->bulk[i].configured = true; return true; }
int xhci_bulk_submit(struct usb_bulk* bulk, unsigned stream, uint64_t physical, uint32_t length, struct usb_bulk_transfer* t) {
    if (dev.gone) return -19;
    assert(bulk->configured && (bulk->streams ? stream && stream < USB_BULK_STREAMS : !stream) && length);
    if (bulk->halted) return -32;
    for (unsigned i = 0; i < td_count; i++) if (tds[i].pipe == bulk && tds[i].stream == stream) return -16;
    assert(td_count < 8); memset(t, 0, sizeof(*t)); t->length = length;
    tds[td_count++] = (struct td){bulk, stream, t, (uint8_t*)(uintptr_t)physical, length}; return 0;
}
bool xhci_bulk_reset(struct usb_bulk* bulk) { assert(in_worker); if (dev.gone) return false; cancel(bulk); bulk->halted = false; return true; }
void xhci_bulk_stop(struct usb_bulk* bulk) { if (cancel(bulk)) bulk->halted = true; }

/* ---- the disk ---- */
enum { NORMAL, SILENT, SILENT_DATA, DEAD, STALL_DATA, BAD_SIGNATURE, WRONG_TAG, BIG_RESIDUE, PHASE_ERROR, RANDOM };
static struct {
    int mode, stage; bool uas, in, removable, medium, stall_errors; unsigned commands, resets;
    uint8_t cdb[16], status, sense[18], data[65536 + 64]; uint32_t tag, length, moved, answer, block; uint64_t last;
} unit;
enum { COMMAND, DATA_IN, DATA_OUT, STATUS, READY };
static uint8_t disk[BLOCKS * 512], config[160]; static unsigned config_length;
static void be(uint8_t* p, uint64_t v, unsigned n) { while (n--) { p[n] = (uint8_t)v; v >>= 8; } }
static uint64_t eb(const uint8_t* p, unsigned n) { uint64_t v = 0; while (n--) v = v << 8 | *p++; return v; }
static void le(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t el(const uint8_t* p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void refuse(uint8_t key, uint8_t asc) { memset(unit.sense, 0, 18); unit.sense[0] = 0x70; unit.sense[2] = key; unit.sense[7] = 10; unit.sense[12] = asc; unit.status = 2; unit.answer = 0; }
static void scramble(uint8_t* p, unsigned n) { for (unsigned k = 1 + rnd(4); k; k--) p[rnd(n)] = (uint8_t)rnd(256); }
static void execute(void) {
    const uint8_t* c = unit.cdb; unit.commands++; unit.status = 0; unit.answer = 0; unit.moved = 0; memset(unit.data, 0, 256);
    if (c[0] != 0x12 && c[0] != 0x03 && c[0] != 0xA0 && !unit.medium) { refuse(2, 0x3A); return; }
    switch (c[0]) {
    case 0x00: case 0x1B: case 0x1E: case 0x35: break;
    case 0x03: memcpy(unit.data, unit.sense, 18); unit.answer = 18; break;
    case 0x12: unit.data[1] = unit.removable ? 0x80 : 0; unit.data[2] = 6; unit.data[4] = 31; memcpy(unit.data + 8, "SIM     STICK           1.0 ", 28); unit.answer = 36; break;
    case 0x1A: unit.data[0] = 23; unit.data[4] = 0x08; unit.data[5] = 18; unit.data[6] = 0x04; unit.answer = 24; break;
    case 0x25: be(unit.data, unit.last > 0xFFFFFFFEULL ? 0xFFFFFFFFULL : unit.last, 4); be(unit.data + 4, unit.block, 4); unit.answer = 8; break;
    case 0x9E: be(unit.data, unit.last, 8); be(unit.data + 8, unit.block, 4); unit.answer = 32; break;
    case 0xA0: be(unit.data, 8, 4); unit.answer = 16; break;
    case 0x28: case 0x2A: {
        uint64_t lba = eb(c + 2, 4), n = eb(c + 7, 2);
        if (lba + n > BLOCKS || n > 128) { refuse(5, 0x21); break; }
        if (c[0] == 0x28) { memcpy(unit.data, disk + lba * 512, n * 512); unit.answer = (uint32_t)n * 512; }
        break; }
    default: refuse(5, 0x20);
    }
    if (unit.mode == RANDOM) {
        if (rnd(2)) scramble(unit.data, 64);
        if (!rnd(6)) unit.answer = rnd(65536);
        if (!rnd(6)) { refuse((uint8_t)rnd(16), (uint8_t)rnd(256)); if (rnd(2)) scramble(unit.sense, 18); }
    }
}
static void stored(void) { if (unit.cdb[0] == 0x2A && !unit.status) memcpy(disk + eb(unit.cdb + 2, 4) * 512, unit.data, eb(unit.cdb + 7, 2) * 512); }
/* The controller writes no more than was asked for; random descriptors can name the wrong pipe for a purpose. */
static void answer(struct td* d, const uint8_t* from, uint32_t n) { if (n > d->length) n = d->length; memcpy(d->buffer, from, n); complete(d, n < d->length ? 13 : 1, n); }
static bool foreign(struct td* d, uint32_t length) { if (d->length == length) return false; assert(unit.mode == RANDOM); complete(d, 6, 0); return true; }
static void bot_step(void) {
    struct td* d;
    if (unit.stage == COMMAND) {
        if (!(d = queued(0x02))) return;
        if (foreign(d, 31)) return;
        assert(el(d->buffer) == 0x43425355);
        unit.tag = el(d->buffer + 4); unit.length = el(d->buffer + 8); unit.in = d->buffer[12] & 0x80; memcpy(unit.cdb, d->buffer + 15, 16);
        execute(); complete(d, 1, 31); unit.stage = !unit.length ? STATUS : unit.in ? DATA_IN : DATA_OUT;
    } else if (unit.stage == DATA_IN) {
        if (unit.mode == SILENT_DATA || !(d = queued(0x81))) return;
        if (unit.mode == STALL_DATA || (unit.status && unit.stall_errors) || (unit.mode == RANDOM && !rnd(12))) { complete(d, 6, 0); unit.stage = STATUS; return; }
        uint32_t left = (unit.answer < unit.length ? unit.answer : unit.length) - unit.moved, n = left < d->length ? left : d->length;
        bool last = n < d->length || unit.moved + n == unit.length;
        answer(d, unit.data + unit.moved, n); unit.moved += n;
        if (last) unit.stage = STATUS;
    } else if (unit.stage == DATA_OUT) {
        if (unit.mode == SILENT_DATA || !(d = queued(0x02))) return;
        if (unit.mode == RANDOM && !rnd(12)) { complete(d, 6, 0); unit.stage = STATUS; return; }
        assert(unit.moved + d->length <= unit.length && unit.moved + d->length <= 65536);
        memcpy(unit.data + unit.moved, d->buffer, d->length); unit.moved += d->length; complete(d, 1, d->length);
        if (unit.moved == unit.length) { stored(); unit.stage = STATUS; }
    } else {
        if (!(d = queued(0x81))) return;
        if (foreign(d, 13)) return;
        uint8_t csw[13];
        le(csw, unit.mode == BAD_SIGNATURE ? 0x12345678 : 0x53425355); le(csw + 4, unit.tag + (unit.mode == WRONG_TAG)); le(csw + 8, unit.mode == BIG_RESIDUE ? 0xFFFFFFFF : unit.length - unit.moved);
        csw[12] = unit.mode == PHASE_ERROR ? 2 : unit.status ? 1 : 0;
        if (unit.mode == RANDOM && !rnd(8)) scramble(csw, 13);
        unit.stage = COMMAND; answer(d, csw, 13);
    }
}
static void uas_step(void) {
    struct td* d;
    if (unit.stage == COMMAND) {
        if (!(d = queued(0x04))) return;
        if (foreign(d, 32)) return;
        assert(d->buffer[0] == 1); unit.tag = (uint32_t)eb(d->buffer + 2, 2); memcpy(unit.cdb, d->buffer + 16, 16);
        execute(); complete(d, 1, 32);
        bool write = unit.cdb[0] == 0x2A && !unit.status; unit.in = !write;
        unit.stage = !write && !unit.answer ? STATUS : d->pipe && !dev.bulk[1].streams ? READY : write ? DATA_OUT : DATA_IN;
    } else if (unit.stage == READY) {
        if (!(d = queued(0x83))) return;
        uint8_t iu[4] = {unit.in ? 6 : 7}; be(iu + 2, unit.tag, 2);
        if (unit.mode == RANDOM && !rnd(8)) scramble(iu, 4);
        unit.stage = unit.in ? DATA_IN : DATA_OUT; answer(d, iu, 4);
    } else if (unit.stage == DATA_IN) {
        if (unit.mode == SILENT_DATA || !(d = queued(0x81))) return;
        if (unit.mode == STALL_DATA || (unit.mode == RANDOM && !rnd(12))) { complete(d, 6, 0); unit.stage = STATUS; return; }
        answer(d, unit.data, unit.answer); unit.stage = STATUS;
    } else if (unit.stage == DATA_OUT) {
        if (unit.mode == SILENT_DATA || !(d = queued(0x02))) return;
        assert(d->length <= 65536); memcpy(unit.data, d->buffer, d->length); stored(); complete(d, 1, d->length); unit.stage = STATUS;
    } else {
        if (!(d = queued(0x83))) return;
        uint8_t iu[34] = {0}; unsigned sense = unit.status ? 18 : 0;
        iu[0] = 3; be(iu + 2, unit.tag + (unit.mode == WRONG_TAG), 2); iu[6] = unit.status; be(iu + 14, sense, 2); memcpy(iu + 16, unit.sense, sense);
        unsigned length = 16 + sense;
        if (unit.mode == RANDOM && !rnd(8)) { scramble(iu, 16); length = rnd(length + 1); }
        unit.stage = COMMAND; answer(d, iu, length);
    }
}
static void device_step(void) { if (attached && !dev.gone && unit.mode != SILENT && unit.mode != DEAD) { if (unit.uas) uas_step(); else bot_step(); } }
int usb_control(struct usb_device* device, uint8_t type, uint8_t request, uint16_t value, uint16_t index, void* data, uint16_t length) {
    assert(device == &dev && in_worker); (void)index;
    if (dev.gone) return -19;
    if (unit.mode == DEAD) { advance(5 * SECOND); return -110; }
    advance(100000);
    if (type == 0x80 && request == 6) {
        uint8_t text[] = {10, 3, 'S', 0, 'I', 0, 'M', 0, '1', 0}, device_descriptor[18] = {18, 1, 0, 3, 0, 0, 0, 9, 0, 0, 0, 0, 0, 0, 1, 2, 3, 1};
        const uint8_t* from = value >> 8 == 2 ? config : value >> 8 == 1 ? device_descriptor : text;
        unsigned n = value >> 8 == 2 ? config_length : value >> 8 == 1 ? 18 : sizeof(text); if (n > length) n = length;
        memcpy(data, from, n); if (unit.mode == RANDOM && value >> 8 != 2 && !rnd(4)) scramble(data, n);
        return (int)n;
    }
    if (type == 0xA1 && request == 0xFE) { *(uint8_t*)data = unit.mode == RANDOM ? (uint8_t)rnd(4) : 0; return 1; }
    if (type == 0x21 && request == 0xFF) { unit.stage = COMMAND; unit.resets++; return 0; }
    if (type == 0x02 && request == 1) { if (unit.uas) unit.stage = COMMAND; return 0; }
    assert((type == 0x00 && request == 9) || (type == 0x01 && request == 11)); return 0;
}

#include "../arch/x86_64/usbstorage.c"
#include "../arch/x86_64/scsi.c"

/* ---- cases ---- */
static void add(const uint8_t* bytes, unsigned n) { memcpy(config + config_length, bytes, n); config_length += n; }
static void endpoint(uint8_t address, uint8_t pipe, bool super) {
    add((uint8_t[]){7, 5, address, 2, 0, super ? 4 : 2, 0}, 7);
    if (super) add((uint8_t[]){6, 0x30, 0, pipe > 1 ? 2 : 0, 0, 0}, 6);
    if (pipe) add((uint8_t[]){4, 0x24, pipe, 0}, 4);
}
static void describe(bool uas, bool super) {
    config_length = 0; add((uint8_t[]){9, 2, 0, 0, 1, 1, 0, 0x80, 50}, 9);
    add((uint8_t[]){9, 4, 0, 0, 2, 8, 6, 0x50, 0}, 9); endpoint(0x81, 0, super); endpoint(0x02, 0, super);
    if (uas) { add((uint8_t[]){9, 4, 0, 1, 4, 8, 6, 0x62, 0}, 9); endpoint(0x04, 1, super); endpoint(0x83, 2, super); endpoint(0x81, 3, super); endpoint(0x02, 4, super); }
    config[2] = (uint8_t)config_length; config[3] = (uint8_t)(config_length >> 8);
}
static void insert(int mode, bool uas, bool super) {
    memset(&dev, 0, sizeof(dev)); memset(&unit, 0, sizeof(unit));
    dev.hc = (struct xhci*)(void*)&dev; dev.speed = super ? USB_SPEED_SUPER : USB_SPEED_HIGH; dev.configuration = 1; dev.slot = 1;
    unit.mode = mode; unit.uas = uas; unit.medium = true; unit.last = BLOCKS - 1; unit.block = 512;
    describe(uas, super); unplug_at = 0; kicked = false; sim_cpu.task = (struct task*)(void*)&dev;
}
static bool attach(void) { attached = true; in_worker = true; bool ok = usbstorage_attach(&dev); in_worker = false; return ok; }
static void unplug(void) {   /* usb.c release_classes: the controller is told first, then the class driver */
    assert(!in_worker); in_worker = true; dev.gone = true; cancel(NULL); dev.stopped = true;
    usbstorage_detach(&dev); attached = false; unplug_at = 0; in_worker = false;
}
static void leave(void) { if (attached) unplug(); reap(); assert(!td_count && !disk_count); memory_end(); }
static uint64_t elapsed;
static int request(uint64_t lba, uint32_t count, uint8_t* buffer, bool write) {
    assert(disk_count); struct block_device* d = disks[0]; uint64_t begin = now; slept = 0;
    int r = write ? d->ops->write(d, lba, count, buffer) : d->ops->read(d, lba, count, buffer);
    assert(!td_count);                                    /* the buffer is the caller's again */
    elapsed = now - begin; return r;
}
static uint8_t a[300 * 512], b[300 * 512];
static void fill(uint8_t* p, unsigned n) { for (unsigned i = 0; i < n; i++) p[i] = (uint8_t)rnd(256); }
static void ordinary(bool uas, bool super) {
    insert(NORMAL, uas, super); assert(attach() && disk_count == 1);
    struct block_device* d = disks[0]; assert(d->blocks == BLOCKS && d->block_size == 512 && !d->read_only && !strcmp(d->serial, "SIM1"));
    for (int pass = 0; pass < 2; pass++) {
        direct = pass; fill(a, sizeof(a));
        assert(!request(100, 300, a, true) && !request(100, 300, b, false) && !memcmp(a, b, sizeof(a)) && !memcmp(disk + 51200, a, sizeof(a)));
        assert(!request(399, 1, b, false) && !memcmp(b, a + 299 * 512, 512));
    }
    assert(!d->ops->flush(d));
    assert(request(BLOCKS - 1, 2, b, false) && !request(0, 8, b, false));   /* behind the end: refused, the disk goes on */
    unit.stall_errors = true; assert(request(BLOCKS - 1, 2, b, false) && !request(0, 8, b, false));
    leave();
}
static void silent(bool uas, bool super) {
    insert(NORMAL, uas, super); assert(attach()); unit.mode = SILENT_DATA;
    assert(request(0, 128, b, false) && elapsed > 59 * SECOND && elapsed < 70 * SECOND && slept > elapsed / 10 * 9);
    assert(request(0, 1, b, false) && elapsed < SECOND);                    /* offline */
    leave();
    insert(NORMAL, uas, super); assert(attach()); unit.mode = DEAD;          /* not even its reset is answered */
    assert(request(0, 128, b, true) && elapsed < 120 * SECOND && slept > elapsed / 10 * 4 && request(0, 1, b, false) && elapsed < SECOND);
    leave();
    insert(NORMAL, uas, super); assert(attach()); unit.mode = SILENT; sim_cpu.task = NULL;   /* the boot CPU's own work */
    assert(request(0, 1, b, false) && elapsed < 25 * SECOND && !slept);
    leave();
    insert(NORMAL, uas, super); assert(attach()); unit.mode = SILENT;        /* it comes back after the first time-out */
    assert(request(0, 1, b, false)); leave();
}
static void surprise(bool uas, bool super) {
    for (unsigned k = 0; k < 400; k++) {
        insert(NORMAL, uas, super); assert(attach()); direct = k & 1; if (k % 3 == 0) unit.mode = SILENT_DATA;
        unplug_at = now + (k % 3 ? k * 700 : k * 100000) + 1;
        int r = 0; for (unsigned i = 0; i < 50 && !r && attached; i++) r = request(rnd(BLOCKS - 200), 1 + rnd(200), b, rnd(2));
        assert(attached ? !r : 1); if (k % 3 == 0) assert(r && elapsed < SECOND);
        leave();
    }
    insert(DEAD, uas, super); assert(!attach()); leave();
    insert(SILENT, uas, super); attach(); assert(!disk_count); leave();
}
static void wrong(void) {
    static const int modes[] = {STALL_DATA, BAD_SIGNATURE, WRONG_TAG, PHASE_ERROR};
    for (unsigned i = 0; i < 4; i++) { insert(NORMAL, false, true); assert(attach()); unit.mode = modes[i]; assert(request(0, 4, b, false) && elapsed < 10 * SECOND); leave(); }
    insert(NORMAL, false, true); assert(attach()); unit.mode = BIG_RESIDUE; assert(!request(0, 4, b, false)); leave();
    insert(NORMAL, true, true); assert(attach()); unit.mode = WRONG_TAG; assert(request(0, 4, b, false)); leave();
    insert(NORMAL, true, false); assert(attach()); unit.mode = STALL_DATA; assert(request(0, 4, b, false)); leave();
    static const struct { uint64_t last; uint32_t block; bool ok; } sizes[] = {{(1ULL << 62) / 512 - 2, 512, true}, {(1ULL << 62) / 512, 512, false}, {~0ULL, 512, false}, {~0ULL - 1, 4096, false}, {99, 0, false}, {99, 513, false}, {99, 4096, true}};
    for (unsigned i = 0; i < 7; i++) { insert(NORMAL, false, true); unit.last = sizes[i].last; unit.block = sizes[i].block; assert(attach() && disk_count == sizes[i].ok); leave(); }
}
static void service(void) { now += 3 * SECOND; in_worker = true; usbstorage_service(); in_worker = false; }
static void card_reader(void) {
    insert(NORMAL, false, true); unit.removable = true; unit.medium = false; assert(attach() && !disk_count);
    service(); assert(!disk_count); unit.medium = true; service(); assert(disk_count == 1 && !request(5, 9, b, false) && !memcmp(b, disk + 5 * 512, 9 * 512));
    unit.medium = false; service(); assert(!disk_count); reap(); unit.medium = true; service(); assert(disk_count == 1); leave();
}
static void random_disks(void) {
    unsigned bound = 0, seen = 0, good = 0, failed = 0;
    for (unsigned k = 0; k < 2500; k++) {
        bool uas = rnd(2), super = rnd(2); insert(RANDOM, uas, super); unit.stall_errors = rnd(2); direct = rnd(2);
        if (!rnd(3)) for (unsigned i = 1 + rnd(3); i; i--) config[4 + rnd(config_length - 4)] = (uint8_t)rnd(256);
        if (attach()) bound++;
        unit.uas = dev.class_state[0] && ((struct ustor*)dev.class_state[0])->protocol == PROTOCOL_UAS;
        if (disk_count) seen++;
        if (!rnd(3)) unplug_at = now + rnd(2000000);
        for (unsigned i = 0; i < 6 && disk_count; i++) {
            struct block_device* d = disks[0]; uint32_t n = 1 + rnd(200), room = sizeof(b) / d->block_size; if (n > room) n = room;
            if (request(d->blocks > 400 ? rnd(400) : 0, n, b, rnd(3) == 0)) failed++; else good++;
        }
        if (attached) service();
        leave();
    }
    printf("hostile: %u of 2500 bound, %u with a disk, %u requests good, %u failed\n", bound, seen, good, failed);
    assert(bound > 1000 && seen > 300 && good > 300 && failed > 300);
}
int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0); fill(disk, sizeof(disk));
    for (int k = 0; k < 3; k++) ordinary(k > 0, k < 2);
    puts("read, write, flush, errors: BOT, UAS with streams, UAS without PASSED");
    for (int k = 0; k < 3; k++) silent(k > 0, k < 2);
    puts("a disk that stops answering: sleeps, bounded, offline, buffer free PASSED");
    for (int k = 0; k < 3; k++) surprise(k > 0, k < 2);
    puts("a disk that leaves during transfers: no memory freed under them PASSED");
    wrong(); card_reader();
    puts("wrong answers, impossible capacities, card reader PASSED");
    random_disks();
    puts("USB STORAGE SIMULATOR TESTS PASSED"); return 0;
}
