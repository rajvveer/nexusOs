/* Basic native character devices; random bytes use the same checked source as getrandom. */
#include "native.h"
#include "../../kernel/port.h"
#include "../../kernel/string.h"
#include "gpu.h"
#include "gpu_memory.h"
#include "hwnode.h"
#include "sound_hw.h"
#include "random.h"

enum { DIRECTORY, NULL_DEVICE, ZERO_DEVICE, RANDOM_DEVICE, URANDOM_DEVICE, FRAMEBUFFER, INPUT_DIRECTORY, KEYBOARD, MOUSE,
       SOUND_DIRECTORY, SOUND_CONTROL, SOUND_PCM, DRI_DIRECTORY, DRI_CARD, DRI_RENDER, DMABUF, SYNC_FILE, PTS_DIRECTORY, SHM_DIRECTORY, RTC_DEVICE, NET_DIRECTORY,
       SOUND_CAPTURE, BINDER, HWBINDER, VNDBINDER, MQUEUE_DIRECTORY, FULL_DEVICE, GHOST_DEVICE, DEVICE_COUNT };
static const char* paths[] = {"/dev", "/dev/null", "/dev/zero", "/dev/random", "/dev/urandom", "/dev/fb0", "/dev/input", "/dev/input/event0", "/dev/input/event1",
                              "/dev/snd", "/dev/snd/controlC0", "/dev/snd/pcmC0D0p", "/dev/dri", "/dev/dri/card0", "/dev/dri/renderD128",
                              "/dmabuf:", "anon_inode:sync_file", "/dev/pts", "/dev/shm", "/dev/rtc0", "/dev/net", "/dev/snd/pcmC0D0c",
                              "/dev/binder", "/dev/hwbinder", "/dev/vndbinder",   /* binder.c opens these as descriptor objects */
                              "/dev/mqueue", "/dev/full", "/dev/ghost"};
static const unsigned numbers[] = {0, 0x103, 0x105, 0x108, 0x109, 0x1D00, 0, 0xD40, 0xD41, 0, 0x7400, 0x7410, 0, 0xE200, 0xE280, 0, 0, 0, 0, 0xFD00, 0, 0x7418, 0xA3C, 0xA3D, 0xA3E, 0, 0x107, 0xAFC};

/* Ghost uses only an explicitly assigned QEMU COM2. Check that the host provided
 * the option in fw_cfg: a command line embedded in a kernel or disk is insufficient.
 * Test boot_option first, so an ordinary boot never probes even the firmware ports here. */
enum { GHOST_COM = 0x2F8, GHOST_LSR = GHOST_COM + 5, GHOST_SCR = GHOST_COM + 7 };
static struct input_reader* ghost_owner;   /* open description, shared across fork and dup, under the big lock */
static bool ghost_error;
static bool ghost_requested(void) {
    static const char key[] = "nexus.ghost=1", name[] = "opt/nexus/cmdline";
    if (!boot_option(key)) return false;
    port_word_out(0x510, 0);
    for (unsigned i = 0; i < 4; i++) if (port_byte_in(0x511) != "QEMU"[i]) return false;
    port_word_out(0x510, 0x19);
    uint32_t count = 0;
    for (unsigned i = 0; i < 4; i++) count = (count << 8) | port_byte_in(0x511);
    if (count > 0x1000) return false;
    for (unsigned i = 0; i < count; i++) {
        uint8_t entry[64];
        for (unsigned j = 0; j < sizeof(entry); j++) entry[j] = port_byte_in(0x511);
        if (memcmp(entry + 8, name, sizeof(name))) continue;
        uint32_t size = (uint32_t)entry[0] << 24 | (uint32_t)entry[1] << 16 | entry[2] << 8 | entry[3];
        uint16_t item = entry[4] << 8 | entry[5];
        if (item < 0x20 || item >= 0x4000 || size > NEXUS_BOOT_CMDLINE_MAX) return false;
        port_word_out(0x510, item);
        unsigned matched = 0;
        for (unsigned j = 0; j <= size; j++) {
            uint8_t c = j == size ? 0 : port_byte_in(0x511);
            if (!c || c == ' ' || c == '\r' || c == '\n' || c == '\t') {
                if (matched == sizeof(key) - 1) return true;
                if (!c) return false;
                matched = 0;
            } else matched = matched < sizeof(key) - 1 && c == key[matched] ? matched + 1 : sizeof(key);
        }
        return false;
    }
    return false;
}
static bool ghost_present(void) {
    static int present = -1;
    if (present < 0) {
        present = 0;
        if (ghost_requested() && port_byte_in(GHOST_LSR) != 0xFF) {
            uint8_t saved = port_byte_in(GHOST_SCR);
            port_byte_out(GHOST_SCR, 0x55); bool ok = port_byte_in(GHOST_SCR) == 0x55;
            port_byte_out(GHOST_SCR, 0xAA); present = ok && port_byte_in(GHOST_SCR) == 0xAA;
            port_byte_out(GHOST_SCR, saved);
        }
    }
    return present != 0;
}
static bool ghost_user(void) {
    struct credentials* who = credentials_current();
    uint32_t uid = seat_console_uid();
    /* Exclude root and init, whose tokens are exempt from seat revocation. Check
     * again on use, including inherited descriptions and descriptors passed over a socket. */
    return uid && task_pid() > 1 && !namespace_id(credentials_namespace(who)) &&
           task_pid_namespace() == pid_namespace_root() && !filesystem_mntns(NULL) && !mntns_chrooted() &&
           credentials_kernel_id(who, false, 0) == uid && credentials_kernel_id(who, false, 1) == uid &&
           credentials_kernel_id(who, false, 3) == uid;
}
static int ghost_check(uint64_t flags, bool granted) {
    if (!ghost_present()) return -19;
    if (granted || !ghost_user()) return -13;
    if ((flags & 0x803) != 0x802 || (flags & (0x40 | 0x80 | 0x200 | 0x400))) return -22;   /* O_RDWR | O_NONBLOCK */
    return ghost_owner && !seat_revoked(ghost_owner->seat) ? -11 : 0;
}
static void ghost_open(struct input_reader* reader) {
    reader->seat = seat_open_token();
    ghost_owner = reader;
    ghost_error = false;
    port_byte_out(GHOST_COM + 3, 3); port_byte_out(GHOST_COM + 1, 0);     /* 8N1, no interrupts */
    port_byte_out(GHOST_COM + 3, 0x83); port_byte_out(GHOST_COM, 1);      /* divisor 1 */
    port_byte_out(GHOST_COM + 1, 0); port_byte_out(GHOST_COM + 3, 3);
    port_byte_out(GHOST_COM + 2, 0xC7);   /* reset FIFOs, let QEMU deliver 14-byte batches */
    port_byte_out(GHOST_COM + 4, 3);      /* DTR, RTS */
}
static bool ghost_active(const struct input_reader* reader) {
    return reader && reader == ghost_owner && !seat_revoked(reader->seat) && ghost_user();
}
static unsigned ghost_ready(void) {
    uint8_t status = port_byte_in(GHOST_LSR);
    if (status & 0x1E) ghost_error = true;   /* overrun/line error: never silently continue a damaged stream */
    return ghost_error ? 8U : (status & 1U) | (status & 0x20 ? 4U : 0U);
}
static int64_t ghost_io(struct input_reader* reader, uint64_t buffer, uint64_t count, bool write) {
    if (!ghost_active(reader)) return -19;
    if (!count) return 0;
    uint8_t bytes[64];
    if (count > sizeof(bytes)) count = sizeof(bytes);
    if (!accessible(buffer, count, !write) || (write && copy_from_user(bytes, (const void*)buffer, count))) return -14;
    if (!ghost_active(reader)) return -19;   /* user fault handling can drop the big lock */
    unsigned done = 0;
    while (done < count && (ghost_ready() & (write ? 4U : 1U))) {
        if (write) port_byte_out(GHOST_COM, bytes[done]);
        else bytes[done] = port_byte_in(GHOST_COM);
        done++;
    }
    if (!done) return ghost_error ? -5 : -11;
    if (!write && copy_to_user((void*)buffer, bytes, done)) return -14;
    return done;
}
static bool random_device(unsigned device) { return device == RANDOM_DEVICE || device == URANDOM_DEVICE; }
static bool input_device(unsigned device) { return device == KEYBOARD || device == MOUSE; }
static bool sound_device(unsigned device) { return device == SOUND_CONTROL || device == SOUND_PCM || device == SOUND_CAPTURE; }
static unsigned sound_node(unsigned device) { return device == SOUND_CAPTURE ? 2 : device - SOUND_CONTROL; }   /* sound.c: 0 control, 1 playback, 2 capture */
static bool binder_node(unsigned device) { return device >= BINDER && device <= VNDBINDER; }
static bool drm_device(unsigned device) { return device >= DRI_CARD && device <= SYNC_FILE; }
/* blockio.c (syscall_io_free via kernel.c fd_io_free): reads and writes of these never reach a filesystem, the page cache
 * or a block device, so they need not wait for one: the compositor's input and display and the sound engine keep running
 * while another task owns the disk path. */
bool device_io_free(unsigned device) {
    return input_device(device) || sound_device(device) || random_device(device) || device == DRI_CARD || device == NULL_DEVICE || device == ZERO_DEVICE || device == GHOST_DEVICE;
}
/* Of the display's ioctls DIRTYFB, PAGE_FLIP and the cursor: a compositor shows its frame whatever the disk does. */
bool device_ioctl_io_free(unsigned device, uint32_t command) {
    uint32_t nr = command & 0xFF;
    if (device != DRI_CARD) return device_io_free(device);
    return (command >> 8 & 0xFF) == 'd' && (nr == 0xB1 || nr == 0xB0 || nr == 0xA3 || nr == 0xBB);
}
int device_index(unsigned node) { return DRI_CARD + (int)node; }
int device_node(unsigned device) { return drm_device(device) ? (int)(device - DRI_CARD) : -1; }
static bool directory(unsigned device) { return device == DIRECTORY || device == INPUT_DIRECTORY || device == SOUND_DIRECTORY || device == DRI_DIRECTORY || device == PTS_DIRECTORY || device == SHM_DIRECTORY || device == NET_DIRECTORY || device == MQUEUE_DIRECTORY; }
static bool sound_visible(unsigned device) {   /* card 0 nodes (a USB card can be card 0 without a PCI one) */
    if (device == SOUND_DIRECTORY) { for (unsigned i = 0; i < SOUND_CARDS; i++) if (sound_card_present(i)) return true; return hwnode_any_below("/dev/snd"); }
    return sound_node_available(device == SOUND_CAPTURE ? 2 : device - SOUND_CONTROL);
}
static bool visible(unsigned device) { return device < SOUND_DIRECTORY || (device <= SOUND_PCM && sound_visible(device)) || ((device == DRI_DIRECTORY || device == DRI_CARD) && drm_available()) || (device == DRI_RENDER && drm_render_available()) ||
                                                device == PTS_DIRECTORY || device == SHM_DIRECTORY || device == RTC_DEVICE || device == NET_DIRECTORY || device == MQUEUE_DIRECTORY || device == FULL_DEVICE ||
                                                (device == SOUND_CAPTURE && sound_visible(device)) || binder_node(device) || (device == GHOST_DEVICE && ghost_present()); }
bool device_framebuffer(unsigned device) { return device == FRAMEBUFFER && framebuffer_get(); }
struct memory_file* device_mapping(unsigned device, uint64_t* offset, uint64_t length, struct input_reader* reader) {
    if (device >= DEVICE_HW) return hwnode_mapping(device, offset, length, reader);
    if (drm_device(device)) return drm_mapping(device - DRI_CARD, offset, length, reader);
    return sound_device(device) ? sound_mapping(sound_node(device), *offset, length, reader) : NULL;
}
bool device_physical_mapping(unsigned device, uint64_t offset, uint64_t length, struct input_reader* reader, uint64_t* physical, unsigned* cache, uint32_t* token) {
    return device < DEVICE_HW && drm_device(device) && drm_blob_mapping(device - DRI_CARD, offset, length, reader, physical, cache, token);
}
void device_physical_retain(uint32_t token) { drm_blob_map_retain(token); }
void device_physical_release(uint32_t token) { drm_blob_map_release(token); }
int device_lookup(const char* path) {
    char view[320]; path = mount_virtual_head(path, view, sizeof(view));   /* a container's /dev view (mount.c); no node has a longer name */
    if (!strcmp(path, "/dev/ptmx")) return DEVICE_PTMX;
    if (!strcmp(path, "/dev/tty")) return DEVICE_TTY;
    if (!strncmp(path, "/dev/pts/", 9)) return pty_lookup(path + 9);
    if (!strncmp(path, "/dev/shm/", 9)) return shm_lookup(path + 9);
    if (!strncmp(path, "/dev/mqueue/", 12)) return mqueue_lookup(path + 12);   /* mqueue.c */
    for (unsigned i = 0; i < DEVICE_COUNT; i++) if (visible(i) && !strcmp(path, paths[i])) return i;
    int hw = hwnode_lookup(path); if (hw >= 0) return hw;   /* hot-plug class devices (hwnode.c) */
    return storage_lookup(path);   /* disks, partitions, loop/mapper/fuse nodes (blkdev_node.c) */
}
int device_open_check(unsigned device, uint64_t flags) {
    if (device >= DEVICE_HW) return hwnode_open_check(device, flags);
    bool granted = flags >> 40 & 1; flags &= ~(1ULL << 40);   /* kernel.c: a container's /dev node on disk granted it */
    if (device >= DEVICE_STORAGE) return storage_open_check(device, flags);
    if ((flags & 3) == 3 || (flags & ~(3ULL | 0x40ULL | 0x80ULL | 0x100ULL | 0x200ULL | 0x400ULL | 0x800ULL |
                                      0x101000ULL | 0x80000ULL | 0x10000ULL | 0x20000ULL | 0x8000ULL))) return -22;
    if ((flags & 0xC0) == 0xC0) return -17;
    if (directory(device)) return flags & (3 | 0x200) ? -21 : 0;
    if (flags & 0x10000) return -20;
    /* /dev/random and /dev/urandom are 0666: writes mix into the kernel pool without credit (random.c) */
    if (binder_node(device)) return -6;   /* kernel.c hands these paths to binder_open() before the device table */
    if (drm_device(device)) return device == DRI_CARD || device == DRI_RENDER ? drm_open_check() : -6;
    if (device == RTC_DEVICE) return rtc_device_open_check(flags);   /* power.c */
    if (device == GHOST_DEVICE) return ghost_check(flags, granted);
    if (sound_device(device)) {
        /* root, pid 1 or the seat's console user (seat.c); or a container's node (Android's /dev/snd system:audio
         * 0660: audioserver is in group audio) whose owner, group and mode already allowed this open */
        if (!granted && !seat_device_access()) return -13;
        return sound_open_check(sound_node(device), flags);
    }
    if (device == FRAMEBUFFER || input_device(device)) {
        if (device == FRAMEBUFFER ? !framebuffer_get() : !input_available(device - KEYBOARD)) return -19;
        if (input_device(device) ? !seat_input_access() || (flags & 3) : !seat_device_access()) return -13;
    }
    return 0;
}
uint64_t device_open(unsigned device, uint64_t flags, struct input_reader* reader) {
    bool granted = flags >> 40 & 1; flags &= ~(1ULL << 40);   /* kernel.c: through a container's node (sound.c sizes) */
    if (device >= DEVICE_HW) { hwnode_open(device, flags, reader); return 0; }
    if (device >= DEVICE_STORAGE) { storage_open(device, flags, reader); return 0; }
    if (device == FRAMEBUFFER && (flags & 3)) framebuffer_retain();
    if (input_device(device)) input_open(device - KEYBOARD, reader);
    if (input_device(device) || device == FRAMEBUFFER) reader->seat = seat_open_token();   /* revoked on a session switch */
    if (sound_device(device)) sound_open(sound_node(device), reader, granted);
    if (drm_device(device) && drm_open(device - DRI_CARD, flags, reader)) reader->sequence = 0;
    if (device == RTC_DEVICE) rtc_device_open(reader);
    if (device == GHOST_DEVICE && !ghost_check(flags, granted)) ghost_open(reader);
    return 0;
}
void device_close(unsigned device, uint64_t flags, struct input_reader* reader) {
    if (device >= DEVICE_HW) { hwnode_close(device, flags, reader); return; }
    if (device >= DEVICE_STORAGE) { storage_close(device, flags, reader); return; }
    if (device == FRAMEBUFFER && (flags & 3)) framebuffer_release();
    if (device == GHOST_DEVICE && reader == ghost_owner) { ghost_owner = NULL; ghost_error = false; }
    if (sound_device(device)) sound_close(sound_node(device), reader);
    if (drm_device(device)) drm_close(device - DRI_CARD, reader);
}
int64_t device_io(unsigned device, uint64_t buffer, uint64_t count, bool write, uint64_t* position, uint64_t flags, struct input_reader* reader) {
    if (device >= DEVICE_HW) return hwnode_io(device, buffer, count, write, flags, reader);
    if (device >= DEVICE_STORAGE) return storage_io(device, buffer, count, write, position, flags, reader);
    if (directory(device)) return -21;
    if ((input_device(device) || device == FRAMEBUFFER) && seat_revoked(reader->seat)) return -19;
    if (input_device(device)) return write ? -9 : input_read(device - KEYBOARD, reader, buffer, count, (flags & 0x800) != 0);
    if (sound_device(device)) return sound_io(sound_node(device), buffer, count, write, flags, reader);
    if (drm_device(device)) return drm_io(device - DRI_CARD, buffer, count, write, flags, reader);
    if (device == RTC_DEVICE) return write ? -9 : rtc_device_read(buffer, count, (flags & 0x800) != 0, reader);
    if (device == GHOST_DEVICE) return ghost_io(reader, buffer, count, write);
    if (count > 0x7FFFF000) count = 0x7FFFF000;
    if (random_device(device)) return write ? random_write_user(buffer, count) : random_read_user(buffer, count, device == RANDOM_DEVICE, (flags & 0x800) != 0);
    if (!count || (!write && device == NULL_DEVICE)) return 0;
    if (write && device == FULL_DEVICE) return -28;   /* kabi3: /dev/full: writes ENOSPC, reads zeros (Linux mem.c; LTP splice08) */
    if (device == FRAMEBUFFER) {
        const struct framebuffer_info* fb = framebuffer_get(); if (!fb) return -19;
        if (*position >= fb->size) return write ? -28 : 0;
        if (count > fb->size - *position) count = fb->size - *position;
        if (!accessible(buffer, count, !write)) return -14;
        volatile uint8_t* video = (volatile uint8_t*)mmio_map(fb->physical, fb->size, MMIO_WRITE_COMBINED); /* the console's mapping */
        if (!video) return -19;
        video += *position; uint8_t* data = (void*)buffer;
        if (write ? copy_from_user((void*)video, data, count) : copy_to_user(data, (const void*)video, count)) return -14;
        *position += count; return count;
    }
    if (write) return device == NULL_DEVICE || device == ZERO_DEVICE ? (int64_t)count : device == FULL_DEVICE ? -28 : -9;   /* /dev/full: ENOSPC */
    if (!accessible(buffer, count, true)) return -14;
    if (device == ZERO_DEVICE || device == FULL_DEVICE) { if (clear_user(buffer, count)) return -14; }
    return count;
}
int64_t device_seek(unsigned device, uint64_t* position, int64_t offset, uint64_t whence, struct input_reader* reader) {
    if (device >= DEVICE_HW) return -29;
    if (device >= DEVICE_STORAGE) return storage_seek(device, position, offset, whence);
    if (whence > 2) return -22;
    if (drm_device(device)) return drm_seek(device - DRI_CARD, position, offset, whence, reader);
    if (device == NULL_DEVICE || device == ZERO_DEVICE || device == FULL_DEVICE) { *position = 0; return 0; }
    if ((!directory(device) && device != FRAMEBUFFER) || (directory(device) && whence == 2)) return -29;
    int64_t base = whence == 1 ? (int64_t)*position : whence == 2 ? framebuffer_get()->size : 0, result;
    if (__builtin_add_overflow(base, offset, &result) || result < 0) return -22;
    *position = result; return result;
}
struct fb_fixed {
    char id[16]; uint64_t memory; uint32_t size, type, type_aux, visual;
    uint16_t xpan, ypan, ywrap; uint32_t stride; uint64_t mmio;
    uint32_t mmio_size, accel; uint16_t capabilities, reserved[2];
};
struct fb_field { uint32_t offset, length, msb_right; };
struct fb_variable {
    uint32_t width, height, virtual_width, virtual_height, x, y, bpp, grayscale;
    struct fb_field red, green, blue, alpha;
    uint32_t nonstd, activate, height_mm, width_mm, accel, pixelclock;
    uint32_t left, right, upper, lower, hsync, vsync, sync, mode, rotate, colorspace, reserved[4];
};
_Static_assert(sizeof(struct fb_fixed) == 80 && sizeof(struct fb_variable) == 160, "x86-64 framebuffer ABI");
int device_ioctl(unsigned device, uint64_t command, uint64_t argument, struct input_reader* reader, uint64_t flags) {
    if (device >= DEVICE_HW) return hwnode_ioctl(device, command, argument, reader, flags);
    if (device >= DEVICE_STORAGE) return storage_ioctl(device, command, argument, reader, flags);
    if (input_device(device)) return seat_revoked(reader->seat) ? -19 : input_ioctl(device - KEYBOARD, reader, command, argument);
    if (sound_device(device)) return (int)sound_ioctl(sound_node(device), command, argument, flags, reader);
    if (drm_device(device)) return drm_ioctl(device - DRI_CARD, command, argument, reader, flags);
    if (device == RTC_DEVICE) return rtc_device_ioctl(command, argument);
    if (random_device(device)) return random_ioctl(command, argument);   /* RNDGETENTCNT ... RNDRESEEDCRNG */
    if (device != FRAMEBUFFER) return -25;
    const struct framebuffer_info* fb = framebuffer_get(); if (!fb) return -19;
    if (command == 0x4602) {
        struct fb_fixed info = {0}; strcpy(info.id, gpu_framebuffer_id());
        info.memory = fb->physical; info.size = fb->size; info.visual = 2; info.stride = fb->stride;
        if (!accessible(argument, sizeof(info), true)) return -14;
        return copy_to_user((void*)argument, &info, sizeof(info)) ? -14 : 0;
    }
    if (command == 0x4600) {
        struct fb_variable info = {0}; info.width = info.virtual_width = fb->width; info.height = info.virtual_height = fb->height;
        info.bpp = 32; info.height_mm = info.width_mm = ~0U;
        bool bgr = fb->format == 2;                                       /* NEXUS_FB_XBGR8888: bytes R,G,B,X */
        info.red = (struct fb_field){bgr ? 0 : 16, 8, 0}; info.green = (struct fb_field){8, 8, 0}; info.blue = (struct fb_field){bgr ? 16 : 0, 8, 0};
        if (!accessible(argument, sizeof(info), true)) return -14;
        return copy_to_user((void*)argument, &info, sizeof(info)) ? -14 : 0;
    }
    /* shortcut: fixed firmware mode; add mode setting, panning and vblank with a native GPU driver. */
    return -25;
}
void* device_event_source(unsigned device, const struct input_reader* reader) {
    if (device >= DEVICE_HW) return hwnode_source(device, reader);
    if (device >= DEVICE_STORAGE) return storage_event_source(device, reader);
    if (drm_device(device)) return drm_event_source(device - DRI_CARD, reader);
    if (device == RTC_DEVICE) return rtc_device_source();
    if (random_device(device)) return random_event_source();   /* readable once the CRNG is ready */
    return input_device(device) ? input_source(device - KEYBOARD) : sound_device(device) ? sound_source(sound_node(device)) : NULL;
}
uint32_t device_ready(unsigned device, const struct input_reader* reader) {
    if (device >= DEVICE_HW) return hwnode_ready(device, reader);
    if (device >= DEVICE_STORAGE) return storage_ready(device, reader);
    if (sound_device(device)) return sound_ready(sound_node(device), reader);
    if (drm_device(device)) return drm_ready(device - DRI_CARD, reader);
    if (device == RTC_DEVICE) return rtc_device_ready(reader);
    if (device == GHOST_DEVICE) return ghost_active(reader) ? ghost_ready() : 0x18U;   /* nonblocking, no IRQ wakeups */
    return input_device(device) ? (seat_revoked(reader->seat) ? 1U : input_ready(device - KEYBOARD, reader)) : random_device(device) ? random_poll() : 5U;
}
bool device_seekable(unsigned device) { return device == NULL_DEVICE || device == ZERO_DEVICE || device == FULL_DEVICE || random_device(device); }   /* pread/pwrite as Linux mem.c (kabi3) */
bool device_pollable(unsigned device) { if (device >= DEVICE_HW) return true; if (device >= DEVICE_STORAGE) return storage_pollable(device); return input_device(device) || random_device(device) || sound_device(device) || drm_device(device) || device == RTC_DEVICE; }
void device_stat(unsigned device, struct linux_stat* stat) {
    if (device >= DEVICE_HW) { hwnode_stat(device, stat); return; }
    if (device >= DEVICE_STORAGE) { storage_stat(device, stat); return; }
    if (device >= DEVICE_MQUEUE) { mqueue_device_stat(device, stat); return; }
    if (device >= DEVICE_SHM) { shm_device_stat(device, stat); return; }
    if (device >= DEVICE_PTMX) { pty_device_stat(device, stat); return; }
    memset(stat, 0, sizeof(*stat)); stat->dev = 9; stat->ino = device + 1; stat->nlink = directory(device) ? 2 : 1;
    if (device == PTS_DIRECTORY || device == SHM_DIRECTORY) stat->dev = device == PTS_DIRECTORY ? 11 : 10;   /* devpts / tmpfs mount roots (mountinfo 0:11, 0:10) */
    if (device == MQUEUE_DIRECTORY) stat->dev = 0x13;
    stat->mode = device == SHM_DIRECTORY || device == MQUEUE_DIRECTORY ? 0041777 : directory(device) ? 0040555 : device == FRAMEBUFFER ? 0020600 : input_device(device) ? 0020400 : random_device(device) ? 0020666 :
                 sound_device(device) ? 0020660 : 0020666;
    stat->rdev = numbers[device]; stat->block_size = 4096;
    if (directory(device)) { uint64_t t = hwnode_changed_ns(); stat->mtime = stat->ctime = stat->atime = (int64_t)(t / 1000000000ULL); stat->mtime_ns = stat->ctime_ns = stat->atime_ns = t % 1000000000ULL; }   /* follows hot-plugged nodes (games round, io) */
    if (drm_device(device)) stat->mode = device == DRI_CARD || device == DRI_RENDER ? 0020666 : 0600;
    if (device == RTC_DEVICE || device == GHOST_DEVICE) stat->mode = 0020600;
    stat->uid = credentials_visible_id(device == FRAMEBUFFER || input_device(device) || sound_device(device) || device == GHOST_DEVICE ? seat_console_uid() : 0, false); stat->gid = credentials_visible_id(0, true);
}
void device_description_stat(unsigned device, const struct input_reader* reader, struct linux_stat* stat) {
    device_stat(device, stat);
    if (drm_device(device)) drm_stat(device - DRI_CARD, reader, stat);
}
/* Children of a directory node are the visible paths directly below it, in table order. */
int device_directory(unsigned device, uint64_t position, struct directory_item* item) {
    if (device >= DEVICE_HW) return -20;
    if (device >= DEVICE_STORAGE) return storage_directory(device, position, item);
    if (!directory(device)) return -20;
    memset(item, 0, sizeof(*item)); item->next = position + 1;
    if (position < 2) { strcpy(item->name, position ? ".." : "."); item->inode = position ? 1 : device + 1; item->type = 4; return 1; }
    if (device == PTS_DIRECTORY) return pty_directory(position - 2, item);
    if (device == SHM_DIRECTORY) return shm_directory(position - 2, item);
    if (device == MQUEUE_DIRECTORY) return mqueue_directory(position - 2, item);
    uint64_t index = 2; size_t prefix = strlen(paths[device]);
    for (unsigned child = 0; child < DEVICE_COUNT; child++) {
        const char* name = paths[child] + prefix;
        if (!visible(child) || strncmp(paths[child], paths[device], prefix) || name[0] != '/' || strstr(name + 1, "/")) continue;
        if (index++ != position) continue;
        strcpy(item->name, name + 1); item->inode = child + 1; item->type = directory(child) ? 4 : 2; return 1;
    }
    if (device == DIRECTORY && position - index < 2) { /* terminal nodes served by pty.c */
        strcpy(item->name, position == index ? "ptmx" : "tty"); item->inode = position == index ? DEVICE_PTMX : DEVICE_TTY; item->type = 2; return 1;
    }
    if (device == DIRECTORY) index += 2;
    if (hwnode_directory_entry(paths[device], position - index, item)) return 1;   /* /dev/videoN, uinput, input/eventN, snd/controlC1.. */
    if (device == DIRECTORY) return storage_root_entry(position - index - hwnode_count_below("/dev"), item);   /* disks, loop/mapper/fuse */
    return 0;
}
/* A character special file on a disk (a container's /dev made with mknod, as under Waydroid's LXC): the kernel node
 * with that number, which open() uses instead (block nodes: storage_rdev_path). */
bool device_char_path(uint32_t rdev, char* out, unsigned capacity) {
    unsigned major = (rdev >> 8) & 0xFFF, minor = (rdev & 0xFF) | ((rdev >> 12) & 0xFFF00);
    const char* path = NULL; char pts[24];
    if (major == 1 && minor == 11) path = "/dev/kmsg";
    else if (major == 5 && minor == 0) path = "/dev/tty";
    else if (major == 5 && minor == 2) path = "/dev/ptmx";
    else if (major == 10 && minor == 200) path = "/dev/net/tun";
    else if (major == 10 && minor == 229) path = "/dev/fuse";
    else if (major == 10 && minor == 223) path = "/dev/uinput";
    else if (major == 136 && minor < 4096) {
        char digits[8]; unsigned n = 0, v = minor; do { digits[n++] = (char)('0' + v % 10); v /= 10; } while (v);
        strcpy(pts, "/dev/pts/"); unsigned at = strlen(pts); while (n) pts[at++] = digits[--n]; pts[at] = 0; path = pts;
    } else for (unsigned i = 0; i < DEVICE_COUNT; i++) if (i != GHOST_DEVICE && numbers[i] && numbers[i] == ((major << 8) | minor) && visible(i)) { path = paths[i]; break; }
    if (!path || strlen(path) >= capacity) return false;
    strcpy(out, path); return true;
}
int device_readlink(unsigned device, char* target, unsigned capacity) { return device >= DEVICE_HW ? -22 : device >= DEVICE_STORAGE ? storage_readlink(device, target, capacity) : -22; }
int device_fsync(unsigned device) { return device >= DEVICE_HW ? 0 : device >= DEVICE_STORAGE ? storage_fsync(device) : 0; }
