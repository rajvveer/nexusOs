/* virtio-input (virtio 1.x modern PCI, device id 0x1052): QEMU's virtio-multitouch-pci, virtio-tablet-pci,
 * virtio-keyboard-pci and virtio-mouse-pci (desk3b, wave 3b).
 *
 * Each device becomes an evdev node (/dev/input/eventN, evdev.c) described by its configuration space: ID_NAME,
 * ID_DEVIDS, PROP_BITS, EV_BITS per event type, ABS_INFO per axis (virtio spec 5.8). Events arrive in the event queue
 * (8-byte virtio_input_event buffers the device fills) and go out exactly as the device sends them, SYN_REPORT
 * included - a touchscreen's ABS_MT_SLOT / ABS_MT_TRACKING_ID / ABS_MT_POSITION_X/Y frames (INPUT_PROP_DIRECT) reach
 * Aurora's touch path (aurora_touch.c) unchanged. Keyboards and pointers also feed the console nodes (input.c) like
 * uinput devices do, so the desktop sees them as it sees PS/2 and USB HID.
 * Completion: MSI-X (vector on the boot CPU; the interrupt only wakes it - the queue is drained by virtio_input_poll
 * from the boot CPU's device pass, kernel.c native_io_poll, under the kernel lock evdev needs); without MSI-X the
 * queue is drained whenever that pass runs. INTx is switched off (a polled virtio device must not raise it).
 * The status queue (LED output) is not used. Resume: the queues are negotiated again. */
#include "native.h"
#include "evdev.h"
#include "power.h"
#include "../../kernel/irqflags.h"
#include "../../kernel/pci.h"
#include "../../kernel/string.h"
#include "../../kernel/vga.h"

#define DEVICES 4
#define QUEUE 64
enum { CFG_UNSET = 0, CFG_ID_NAME = 1, CFG_ID_SERIAL = 2, CFG_ID_DEVIDS = 3, CFG_PROP_BITS = 0x10, CFG_EV_BITS = 0x11, CFG_ABS_INFO = 0x12 };
struct vdesc { uint64_t address; uint32_t length; uint16_t flags, next; };
struct vevent { uint16_t type, code; int32_t value; };
struct vinput {
    bool ready; pci_device_t* pci; volatile uint8_t* common; volatile uint8_t* device; uint64_t notify_base; uint32_t multiplier;
    uint16_t size, last_used, avail_index; volatile struct vdesc* descs; volatile uint16_t* avail; volatile uint8_t* used;
    volatile uint16_t* notify; struct vevent* events; int vector; volatile int lock;
    struct evdev* evdev; bool keyboard, pointer, absolute, touch; uint64_t received;
    struct evdev_desc desc;
};
static struct vinput inputs[DEVICES];
static unsigned input_count;
static inline void vbarrier(void) { __asm__ volatile("mfence" ::: "memory"); }
static uint64_t vlock(volatile int* l) { uint64_t f = irq_save(); spin_acquire(l); return f; }
static void vunlock(volatile int* l, uint64_t f) { spin_release(l); irq_restore(f); }
static uint64_t vbar(pci_device_t* d, unsigned bar) {
    if (bar > 5) return 0;
    uint32_t low = pci_read32(d->bus, d->device, d->function, (uint8_t)(0x10 + bar * 4));
    if (low & 1) return 0;
    uint64_t address = low & ~0xFULL;
    if (((low >> 1) & 3) == 2 && bar < 5) address |= (uint64_t)pci_read32(d->bus, d->device, d->function, (uint8_t)(0x14 + bar * 4)) << 32;
    return address;
}
/* device configuration: select/subsel, then size bytes of the union at offset 8 */
static unsigned config(struct vinput* v, uint8_t select, uint8_t subsel, void* out, unsigned capacity) {
    volatile uint8_t* c = v->device;
    c[0] = select; c[1] = subsel; vbarrier();
    unsigned size = c[2]; if (size > capacity) size = capacity;
    for (unsigned i = 0; i < size; i++) ((uint8_t*)out)[i] = c[8 + i];
    return size;
}
static void post_all(struct vinput* v) {   /* every descriptor: one device-writable event buffer */
    for (uint16_t i = 0; i < v->size; i++) {
        v->descs[i].address = virt_to_phys(&v->events[i]); v->descs[i].length = sizeof(struct vevent); v->descs[i].flags = 2; v->descs[i].next = 0;
        v->avail[2 + (v->avail_index % v->size)] = i; v->avail_index++;
    }
    vbarrier(); v->avail[1] = v->avail_index; vbarrier(); *v->notify = 0;
}
static bool setup(struct vinput* v) {   /* negotiate the event queue on the memory allocated at probe */
    volatile uint8_t* c = v->common;
    c[0x14] = 0; for (unsigned i = 0; i < 1000000 && c[0x14]; i++) __asm__ volatile("pause");
    c[0x14] = 1; c[0x14] = 3;
    *(volatile uint32_t*)(c + 0x00) = 1; uint32_t high = *(volatile uint32_t*)(c + 0x04);
    if (!(high & 1)) return false;                                   /* VIRTIO_F_VERSION_1 */
    *(volatile uint32_t*)(c + 0x08) = 0; *(volatile uint32_t*)(c + 0x0C) = 0;
    *(volatile uint32_t*)(c + 0x08) = 1; *(volatile uint32_t*)(c + 0x0C) = 1;
    c[0x14] = 1 | 2 | 8;
    if (!(c[0x14] & 8)) { c[0x14] = 128; return false; }
    *(volatile uint16_t*)(c + 0x10) = 0xFFFF;                        /* no configuration-change vector */
    *(volatile uint16_t*)(c + 0x16) = 0;                             /* queue 0: eventq */
    uint16_t size = *(volatile uint16_t*)(c + 0x18);
    if (!size) return false;
    if (size > QUEUE) size = QUEUE;
    if (size & (size - 1)) { uint16_t p = 1; while ((uint16_t)(p << 1) <= size) p <<= 1; size = p; }
    *(volatile uint16_t*)(c + 0x18) = size; v->size = size;
    memset((void*)v->descs, 0, 4096); memset((void*)v->avail, 0, 4096); memset((void*)v->used, 0, 4096);
    v->avail[0] = v->vector >= 0 ? 0 : 1; v->avail_index = 0; v->last_used = 0;   /* VIRTQ_AVAIL_F_NO_INTERRUPT when polled */
    *(volatile uint16_t*)(c + 0x1A) = v->vector >= 0 ? 0 : 0xFFFF;   /* MSI-X table entry 0 */
    if (v->vector >= 0 && *(volatile uint16_t*)(c + 0x1A) != 0) { *(volatile uint16_t*)(c + 0x1A) = 0xFFFF; v->avail[0] = 1; }
    uint64_t d = virt_to_phys((void*)v->descs), a = virt_to_phys((void*)v->avail), u = virt_to_phys((void*)v->used);
    *(volatile uint32_t*)(c + 0x20) = (uint32_t)d; *(volatile uint32_t*)(c + 0x24) = (uint32_t)(d >> 32);
    *(volatile uint32_t*)(c + 0x28) = (uint32_t)a; *(volatile uint32_t*)(c + 0x2C) = (uint32_t)(a >> 32);
    *(volatile uint32_t*)(c + 0x30) = (uint32_t)u; *(volatile uint32_t*)(c + 0x34) = (uint32_t)(u >> 32);
    v->notify = (volatile uint16_t*)(v->notify_base + (uint64_t)*(volatile uint16_t*)(c + 0x1E) * v->multiplier);
    *(volatile uint16_t*)(c + 0x1C) = 1;
    if (*(volatile uint16_t*)(c + 0x1C) != 1) return false;
    c[0x14] = 1 | 2 | 8 | 4;
    post_all(v);
    return true;
}
static void input_interrupt(unsigned vector, void* context) { (void)vector; (void)context; }   /* wakes the boot CPU: virtio_input_poll drains */
static void describe(struct vinput* v) {
    struct evdev_desc* d = &v->desc; memset(d, 0, sizeof(*d));
    char name[128] = ""; unsigned n = config(v, CFG_ID_NAME, 0, name, sizeof(name) - 1); name[n] = 0;
    memcpy(d->name, name, n < EVDEV_NAME - 1 ? n : EVDEV_NAME - 1);
    if (!d->name[0]) strcpy(d->name, "virtio input");
    char serial[64] = ""; n = config(v, CFG_ID_SERIAL, 0, serial, sizeof(serial) - 1); serial[n] = 0; memcpy(d->uniq, serial, n < 63 ? n : 63);
    uint16_t ids[4] = {BUS_VIRTUAL, 0x0627, 0, 1};
    if (config(v, CFG_ID_DEVIDS, 0, ids, sizeof(ids)) < 8) { ids[0] = BUS_VIRTUAL; ids[1] = 0x0627; }
    d->bustype = ids[0]; d->vendor = ids[1]; d->product = ids[2]; d->version = ids[3];
    strcpy(d->phys, "virtio");
    config(v, CFG_PROP_BITS, 0, d->prop, sizeof(d->prop));
    static const struct { unsigned type; unsigned offset, bytes; } maps[] = {
        {EV_KEY, __builtin_offsetof(struct evdev_desc, key), sizeof(((struct evdev_desc*)0)->key)},
        {EV_REL, __builtin_offsetof(struct evdev_desc, rel), sizeof(((struct evdev_desc*)0)->rel)},
        {EV_ABS, __builtin_offsetof(struct evdev_desc, abs), sizeof(((struct evdev_desc*)0)->abs)},
        {EV_MSC, __builtin_offsetof(struct evdev_desc, msc), sizeof(((struct evdev_desc*)0)->msc)},
        {EV_LED, __builtin_offsetof(struct evdev_desc, led), sizeof(((struct evdev_desc*)0)->led)},
        {EV_SW, __builtin_offsetof(struct evdev_desc, sw), sizeof(((struct evdev_desc*)0)->sw)}};
    evdev_set_bit(d->ev, EV_SYN);
    for (unsigned i = 0; i < sizeof(maps) / sizeof(*maps); i++) {
        uint8_t bits[128] = {0}; unsigned got = config(v, CFG_EV_BITS, (uint8_t)maps[i].type, bits, sizeof(bits));
        if (!got) continue;
        memcpy((uint8_t*)d + maps[i].offset, bits, got < maps[i].bytes ? got : maps[i].bytes);
        evdev_set_bit(d->ev, maps[i].type);
    }
    for (unsigned a = 0; a <= ABS_MAX; a++) {
        if (!evdev_test_bit(d->abs, a)) continue;
        struct { uint32_t min, max, fuzz, flat, res; } info = {0, 0, 0, 0, 0};
        if (config(v, CFG_ABS_INFO, (uint8_t)a, &info, sizeof(info)) >= 8) {
            d->absinfo[a].minimum = (int32_t)info.min; d->absinfo[a].maximum = (int32_t)info.max; d->absinfo[a].fuzz = (int32_t)info.fuzz;
            d->absinfo[a].flat = (int32_t)info.flat; d->absinfo[a].resolution = (int32_t)info.res;
        }
        if (d->absinfo[a].maximum < d->absinfo[a].minimum) d->absinfo[a].maximum = d->absinfo[a].minimum;
    }
    v->touch = evdev_is_touchscreen(d);
    for (unsigned k = 1; k < 0x100 && !v->keyboard; k++) v->keyboard = evdev_test_bit(d->key, k);
    v->absolute = !v->touch && evdev_test_bit(d->abs, ABS_X) && evdev_test_bit(d->abs, ABS_Y) && (evdev_test_bit(d->key, 0x110) || evdev_test_bit(d->key, 0x14A));
    v->pointer = !v->touch && (v->absolute || evdev_test_bit(d->rel, 0) || evdev_test_bit(d->rel, 1));
}
static void probe(pci_device_t* d) {
    if (input_count == DEVICES) return;
    struct vinput* v = &inputs[input_count];
    uint64_t common = 0, notify = 0, device = 0; uint32_t multiplier = 0;
    uint8_t cap = pci_read8(d->bus, d->device, d->function, 0x34) & 0xFC;
    for (unsigned guard = 0; cap && guard < 48; guard++, cap = pci_read8(d->bus, d->device, d->function, (uint8_t)(cap + 1)) & 0xFC) {
        if (pci_read8(d->bus, d->device, d->function, cap) != 0x09) continue;
        uint8_t type = pci_read8(d->bus, d->device, d->function, (uint8_t)(cap + 3)), bar = pci_read8(d->bus, d->device, d->function, (uint8_t)(cap + 4));
        uint32_t offset = pci_read32(d->bus, d->device, d->function, (uint8_t)(cap + 8)), length = pci_read32(d->bus, d->device, d->function, (uint8_t)(cap + 12));
        uint64_t base = vbar(d, bar); if (!base || !length) continue;
        if (type == 1 && !common) common = (uint64_t)(uintptr_t)mmio_map(base + offset, length, MMIO_UNCACHED);
        if (type == 2 && !notify) { notify = (uint64_t)(uintptr_t)mmio_map(base + offset, length, MMIO_UNCACHED); multiplier = pci_read32(d->bus, d->device, d->function, (uint8_t)(cap + 16)); }
        if (type == 4 && !device) device = (uint64_t)(uintptr_t)mmio_map(base + offset, length, MMIO_UNCACHED);
    }
    if (!common || !notify || !device) { vga_print("[64] VIRTIO INPUT device without modern capabilities: not used\n"); return; }
    uint16_t command = pci_read16(d->bus, d->device, d->function, PCI_COMMAND);
    pci_write32(d->bus, d->device, d->function, PCI_COMMAND, (command | 6U | 0x400U) & 0xFFFFU);   /* memory, bus master, INTx off */
    uint64_t descs = arena_alloc(4096), avail = arena_alloc(4096), used = arena_alloc(4096), events = arena_alloc(4096);
    if (!descs || !avail || !used || !events) {
        if (descs) arena_free(descs, 4096); if (avail) arena_free(avail, 4096); if (used) arena_free(used, 4096); if (events) arena_free(events, 4096);
        return;
    }
    memset(v, 0, sizeof(*v));
    v->pci = d; v->common = (volatile uint8_t*)common; v->device = (volatile uint8_t*)device; v->notify_base = notify; v->multiplier = multiplier;
    v->descs = (void*)descs; v->avail = (void*)avail; v->used = (void*)used; v->events = (struct vevent*)events; v->vector = -1;
    if (pci_find_capability(d, 0x11)) {   /* MSI-X: entry 0 -> a vector on the boot CPU */
        int vector = irq_alloc_vector(0);
        if (vector >= 0 && !irq_register((unsigned)vector, input_interrupt, v) && !pci_enable_msix(d, 0, (unsigned)vector, 0)) v->vector = vector;
        else if (vector >= 0) irq_free_vector((unsigned)vector);
    }
    describe(v);
    if (!setup(v)) { vga_print("[64] VIRTIO INPUT negotiation failed\n"); v->common[0x14] = 128; return; }
    v->evdev = evdev_create(&v->desc, NULL, v);
    if (!v->evdev) { vga_print("[64] VIRTIO INPUT no free evdev slot\n"); v->common[0x14] = 128; return; }
    if (v->keyboard) { uint8_t keys[96]; memcpy(keys, v->desc.key, 96); for (unsigned k = 0x100; k < 96 * 8; k++) keys[k / 8] &= (uint8_t)~(1U << (k % 8)); input_source_attach(0, keys, false); }
    if (v->pointer) { uint8_t buttons[96] = {0}; for (unsigned k = 0x110; k < 0x118; k++) if (evdev_test_bit(v->desc.key, k)) evdev_set_bit(buttons, k); input_source_attach(1, buttons, v->absolute); }
    v->ready = true; input_count++;
    char digits[12]; vga_print("[64] VIRTIO INPUT "); vga_print(v->desc.name); vga_print(" event"); uint_to_str((uint32_t)evdev_index(v->evdev), digits); vga_print(digits);
    vga_print(v->touch ? " touchscreen" : v->keyboard ? " keyboard" : v->pointer ? (v->absolute ? " tablet" : " mouse") : " other");
    vga_print(v->vector >= 0 ? " msix\n" : " polled\n");
}
/* one event as the device sent it: into the evdev node, keyboards/pointers also into the console nodes */
static void deliver(struct vinput* v, const struct vevent* e) {
    if (e->type == EV_SYN) {
        if (e->code != SYN_REPORT) return;
        evdev_sync(v->evdev);
        if (v->keyboard) input_source_report(0);
        if (v->pointer) input_source_report(1);
        return;
    }
    evdev_emit(v->evdev, e->type, e->code, e->value);
    if (e->type == EV_KEY && v->keyboard && e->code < 0x100) input_source_key(0, e->code, e->value);
    else if (e->type == EV_KEY && v->pointer && e->code >= 0x110 && e->code < 0x118) input_source_key(1, e->code, e->value);
    else if (e->type == EV_REL && v->pointer && (e->code <= 1 || e->code == 6 || e->code == 8)) input_source_motion(EV_REL, e->code, e->value);
    else if (e->type == EV_ABS && v->absolute && e->code <= 1) {   /* to the console pointer's 0..32767 range */
        const struct evdev_absinfo* a = &v->desc.absinfo[e->code]; int64_t range = (int64_t)a->maximum - a->minimum;
        int64_t value = range > 0 ? ((int64_t)e->value - a->minimum) * 32767 / range : 0; if (value < 0) value = 0; if (value > 32767) value = 32767;
        input_source_motion(EV_ABS, e->code, (int)value);
    }
}
void virtio_input_poll(void) {   /* the boot CPU's device pass (kernel.c native_io_poll), kernel lock held */
    for (unsigned i = 0; i < input_count; i++) {
        struct vinput* v = &inputs[i]; if (!v->ready) continue;
        struct vevent batch[QUEUE]; unsigned count = 0;
        uint64_t f = vlock(&v->lock);
        vbarrier();
        uint16_t used_index = *(volatile uint16_t*)(v->used + 2);
        while (v->last_used != used_index && count < QUEUE) {
            uint32_t id = *(volatile uint32_t*)(v->used + 4 + 8 * (v->last_used % v->size));
            v->last_used++;
            if (id < v->size) {
                batch[count++] = v->events[id];
                v->avail[2 + (v->avail_index % v->size)] = (uint16_t)id; v->avail_index++;   /* the same buffer again */
            }
        }
        if (count) { vbarrier(); v->avail[1] = v->avail_index; vbarrier(); *v->notify = 0; }
        vunlock(&v->lock, f);
        for (unsigned k = 0; k < count; k++) deliver(v, &batch[k]);
        v->received += count;
    }
}
static void input_suspend(void) {}
static bool input_resumed(void) {
    for (unsigned i = 0; i < input_count; i++) {
        struct vinput* v = &inputs[i]; if (!v->ready) continue;
        uint64_t f = vlock(&v->lock); bool ok = setup(v); vunlock(&v->lock, f);
        if (!ok) { v->ready = false; vga_print("[64] VIRTIO INPUT did not come back after resume\n"); }
    }
    return true;
}
void virtio_input_init(void) {
    pci_device_t* list = pci_get_devices(); int count = pci_device_count();
    for (int i = 0; i < count; i++) if (list[i].vendor_id == 0x1AF4 && list[i].device_id == 0x1052 && (pci_read16(list[i].bus, list[i].device, list[i].function, PCI_STATUS) & 0x10)) probe(&list[i]);
    if (input_count) pm_register_hooks("virtio-input", input_suspend, input_resumed);
}
