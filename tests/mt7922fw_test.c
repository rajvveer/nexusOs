/* Host test of arch/x86_64/mt7922fw.c: synthetic Wi-Fi and Bluetooth images (good, truncated, hostile region
   tables) and, when paths are given on the command line (patch, RAM, BT), the real linux-firmware images. */
#define NEXUS_HOSTED 1
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../arch/x86_64/mt7922fw.c"

static void put_be32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void put_le32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint8_t* load(const char* path, uint64_t* size) {
    FILE* f = fopen(path, "rb"); assert(f); fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t* b = malloc((size_t)n); assert(b && fread(b, 1, (size_t)n, f) == (size_t)n); fclose(f); *size = (uint64_t)n; return b;
}


/* Simulated PCIe adapter. Track each announced region and compare each scatter
 * payload with the original image, including the gaps left by non-DL regions. */
struct wlan {
    const uint8_t* patch;
    const uint8_t* ram;
    struct mt7922_patch_info p;
    struct mt7922_ram_info r;
    const uint8_t* cursor;
    unsigned remaining, patches, regions, chunks, release, started, ready, step, fail;
    int acquire, released;
    uint32_t mode[MT7922_PATCH_REGIONS + MT7922_RAM_REGIONS], entry, mode_count;
    uint8_t trace[512];
};
static int mcu(void* context, uint8_t command, const uint8_t* data, unsigned n) {
    struct wlan* w = context;
    assert(w->step < sizeof(w->trace));
    w->trace[w->step++] = command;
    if (command == 16 && !data[0]) w->release++;
    if (w->step == w->fail) return -77;
    switch (command) {
    case 4: assert(w->step == 1 && n == 4 && le32(data) == 1); break;
    case 16:
        assert(n == 4 && le32(data) <= 1);
        return data[0] ? w->acquire : w->released;
    case 1: case 5: {
        assert(n == 12 && !w->remaining);
        uint32_t address = le32(data);
        assert(command == ((address == 0x900000 || address == 0x200000) ? 5 : 1));
        assert(w->mode_count < sizeof(w->mode) / sizeof(w->mode[0]));
        w->mode[w->mode_count++] = le32(data + 8);
        if (!w->release && w->acquire == 2) {
            unsigned i = w->patches++;
            assert(i < w->p.regions && address == w->p.region[i].addr);
            w->cursor = w->patch + w->p.region[i].offset;
            w->remaining = w->p.region[i].len;
        } else {
            while (w->regions < w->r.regions && (w->r.region[w->regions].feature & 64)) w->regions++;
            unsigned i = w->regions++;
            assert(i < w->r.regions && address == w->r.region[i].addr);
            w->cursor = w->ram + w->r.region[i].offset;
            w->remaining = w->r.region[i].len;
        }
        assert(w->remaining == le32(data + 4)); break;
    }
    case 0xee:
        assert(n && n == (w->remaining < 4096 ? w->remaining : 4096) && !memcmp(data, w->cursor, n));
        w->cursor += n; w->remaining -= n; w->chunks++; break;
    case 7: assert(n == 4 && !le32(data) && !w->remaining && w->patches == w->p.regions); break;
    case 2:
        assert(n == 8 && !w->remaining && le32(data) == !!le32(data + 4));
        w->entry = le32(data + 4); w->started++; break;
    default: abort();
    }
    return 0;
}
static int wifi_wait(void* context, enum mt7922_wifi_state state, unsigned ms) {
    struct wlan* w = context;
    assert(w->step < sizeof(w->trace));
    w->trace[w->step++] = state == MT7922_POWER_ON ? 0xf0 : 0xf1;
    if (w->step == w->fail) return -77;
    if (state == MT7922_POWER_ON) assert(w->step == 2 && ms == 1000);
    else { assert(w->started == 1 && ms == 1500); w->ready++; }
    return 0;
}
static struct mt7922_wifi_bus wifi_bus = {NULL, mcu, wifi_wait};
struct pci_sim {
    struct wlan* wlan;
    unsigned tx, replies, short_rx, stale;
    uint8_t status, seq;
};
static int submit(void* context, unsigned ring, const uint8_t* pkt, unsigned size, unsigned timeout) {
    struct pci_sim* pci = context;
    assert(timeout == 2000);
    pci->tx++;
    if (ring == 16) return mcu(pci->wlan, 0xee, pkt, size);
    assert(ring == 17 && size >= 68 && size <= 76);
    assert(le32(pkt) == 0x41000000U + size && le32(pkt + 4) == 0x80010000U);
    assert(le32(pkt + 32) == 0x80000000U + size - 32);
    assert(pkt[37] == 0xa0 && pkt[38] == 3 && pkt[39] == (pci->tx - 1) % 15 + 1);
    for (unsigned i = 8; i < 64; i++) if (i < 32 || i >= 40) assert(!pkt[i]);
    int result = mcu(pci->wlan, pkt[36], pkt + 64, size - 64);
    if (result < 0) return result;
    pci->status = (uint8_t)result; pci->seq = pkt[39]; return 0;
}
static int receive(void* context, uint8_t* rx, unsigned timeout) {
    struct pci_sim* pci = context;
    assert(timeout && timeout <= 2000);
    pci->replies++;
    memset(rx, 0, 36); rx[32] = pci->status;
    rx[29] = pci->replies <= pci->stale ? 0 : pci->seq;
    return pci->short_rx ? 32 : 36;
}
static uint64_t milliseconds(void* context) { return ((struct pci_sim*)context)->replies * 10ULL; }
static int state_wait(void* context, enum mt7922_wifi_state state, unsigned timeout) {
    return wifi_wait(((struct pci_sim*)context)->wlan, state, timeout);
}
static struct mt7922_pcie_bus pci_bus = {NULL, submit, receive, state_wait, milliseconds};
static void wifi_tests(void) {
    uint8_t patch[224 + 4097 + 5] = {0}, ram[510 + 120 + 36] = {0};
    uint8_t* table = ram + 510;
    memcpy(patch + 16, "ALPS", 4); put_be32(patch + 44, 2);
    for (unsigned i = 0; i < 2; i++) {
        uint8_t* sec = patch + 96 + 64 * i;
        put_be32(sec, 2); put_be32(sec + 4, 224 + 4097 * i);
        put_be32(sec + 8, i ? 5 : 4097); put_be32(sec + 12, i ? 0x930000 : 0x900000);
        put_be32(sec + 16, i ? 5 : 4097); put_be32(sec + 20, i ? 0x02000000 : 0x01000003);
    }
    for (unsigned i = 224; i < sizeof(patch); i++) patch[i] = (uint8_t)i;
    for (unsigned i = 0; i < 510; i++) ram[i] = (uint8_t)(i * 13);
    for (unsigned i = 0; i < 3; i++) {
        put_le32(table + i * 40 + 16, (i + 1) * 0x10000);
        put_le32(table + i * 40 + 20, 170);
        table[i * 40 + 24] = i == 0 ? 0x35 : i == 1 ? 0x60 : 0;
    }
    table[120] = 0x10; table[122] = 3;
    struct wlan base = {.patch = patch, .ram = ram, .acquire = 2, .released = 3};
    assert(!mt7922_patch_parse(patch, sizeof(patch), &base.p) && !mt7922_ram_parse(ram, sizeof(ram), &base.r));
    struct wlan w = base; wifi_bus.context = &w;
#define RUN_WIFI() mt7922_wifi_load(&wifi_bus, patch, sizeof(patch), ram, sizeof(ram))
    const uint8_t expected[] = {4, 0xf0, 16, 5, 0xee, 0xee, 1, 0xee, 7, 16, 1, 0xee, 1, 0xee, 2, 0xf1};
    assert(!RUN_WIFI() && w.step == sizeof(expected) && !memcmp(expected, w.trace, sizeof(expected)));
    assert(w.mode[0] == 0x8000000f && w.mode[1] == 0x80000049 && w.mode[2] == 0x8000004d && w.mode[3] == 0x80000000);
    assert(w.mode_count == 4 && w.entry == 0x10000 && w.ready == 1 && w.release == 1);
    w = base;
    struct pci_sim pci = {.wlan = &w, .stale = 2};
    pci_bus.context = &pci;
    assert(!mt7922_wifi_pcie_load(&pci_bus, patch, sizeof(patch), ram, sizeof(ram)) && w.ready);
    assert(w.step == sizeof(expected) && !memcmp(expected, w.trace, sizeof(expected)));
    w = base; pci = (struct pci_sim){.wlan = &w, .short_rx = 1};
    assert(mt7922_wifi_pcie_load(&pci_bus, patch, sizeof(patch), ram, sizeof(ram)) == MT7922_FW_RESPONSE && !w.started);
    w = base; pci = (struct pci_sim){.wlan = &w, .stale = 300};
    assert(mt7922_wifi_pcie_load(&pci_bus, patch, sizeof(patch), ram, sizeof(ram)) == -110 && pci.replies == 200);
    puts("PASS MT7922 PCIe command and raw scatter framing, stale sequence, short packet and timeout");
    for (unsigned i = 1; i <= sizeof(expected); i++) {
        w = base; w.fail = i;
        assert(RUN_WIFI() == -77 && !w.ready && w.release == (i > 3 ? 1u : 0u));
        assert(w.step == i + (i > 3 && i < 10));
    }
    w = base; w.acquire = 1; assert(!RUN_WIFI() && !w.patches && !w.release && w.ready);
    w = base; w.acquire = 0; assert(RUN_WIFI() == MT7922_FW_BUSY && !w.release && w.step == 3);
    w = base; w.released = 0; assert(RUN_WIFI() == MT7922_FW_RESPONSE && !w.started && w.release == 1);
    w = base;
    put_le32(table + 96, 0xfffffff0); assert(RUN_WIFI() == MT7922_FW_BOUNDS && !w.step);
    put_le32(table + 96, 0x30000); put_be32(patch + 180, 0x03000000);
    assert(RUN_WIFI() == MT7922_FW_MODE && !w.step);
    assert(mt7922_ram_parse(ram, 1ULL << 32, &w.r) == MT7922_FW_BOUNDS);
#undef RUN_WIFI
    puts("PASS Wi-Fi MCU sequence, semaphore cleanup, encrypted modes, skipped data, scatter boundaries and every failed command");
}

struct bt_sim {
    const uint8_t* image;
    struct mt7922_bt_info b;
    unsigned next, sent, queries, packets, waits, reset, enabled, calls, fail, busy;
    int skip, bad_reply;
};
static int event(void* context, const uint8_t* cmd, unsigned n) {
    struct bt_sim* s = context;
    if (++s->calls == s->fail) return -77;
    assert(n >= 8 && n <= 258 && cmd[0] == 0x6f && cmd[1] == 0xfc && cmd[2] == n - 3);
    assert(cmd[3] == 1 && cmd[5] == n - 7 && !cmd[6]);
    if (cmd[4] == 6) {
        assert(n == 9 && !cmd[7] && cmd[8] == 1 && s->reset == 1);
        s->enabled++; return 0;
    }
    assert(cmd[4] == 1 && !s->reset);
    while (s->next < s->b.regions && !s->b.region[s->next].len) s->next++;
    unsigned i = s->next;
    assert(i < s->b.regions);
    if (!cmd[7]) {
        assert(n == 61 && !cmd[8] && !memcmp(cmd + 9, s->image + 108 + i * 64, 52));
        if (++s->queries <= s->busy) return 1;
        if (s->skip) { s->next++; return 2; }
        return 0;
    }
    unsigned left = s->b.region[i].len - s->sent;
    assert(n - 8 == (left > 250 ? 250 : left));
    assert(cmd[7] == (!s->sent ? 1 : left <= 250 ? 3 : 2));
    assert(!memcmp(cmd + 8, s->image + s->b.region[i].offset + s->sent, n - 8));
    s->packets++; s->sent += n - 8;
    if (left <= 250) { s->next++; s->sent = 0; }
    return s->bad_reply;
}
static int delay(void* context, unsigned ms) {
    struct bt_sim* s = context;
    if (++s->calls == s->fail) return -77;
    assert(ms == 100 && !s->reset); s->waits++; return 0;
}
static int reset_option(void* context, uint32_t address, uint32_t value) {
    struct bt_sim* s = context;
    if (++s->calls == s->fail) return -77;
    assert(address == 0x74011890 && value == 0x10001 && s->waits && !s->sent);
    for (unsigned i = s->next; i < s->b.regions; i++) assert(!s->b.region[i].len);
    s->reset++; return 0;
}
static struct mt7922_bt_bus bt_bus = {NULL, event, delay, reset_option};
static void bt_tests(void) {
    uint8_t image[288 + 501 + 250] = {0};
    memcpy(image + 16, "ALPS", 4); put_le32(image + 44, 3);
    for (unsigned i = 0; i < 2; i++) {
        uint8_t* map = image + 96 + i * 128;
        put_le32(map, 2); put_le32(map + 4, 288 + i * 501);
        put_le32(map + 8, i ? 250 : 501); put_le32(map + 12, 0x900000 + i * 0x10000);
        put_le32(map + 16, i ? 250 : 501); map[63] = 0xab;
    }
    for (unsigned i = 288; i < sizeof(image); i++) image[i] = (uint8_t)i;
    struct bt_sim base = {.image = image};
    assert(!mt7922_bt_parse(image, sizeof(image), &base.b));
    struct bt_sim s = base; bt_bus.context = &s;
#define RUN_BT() mt7922_bt_load(&bt_bus, 0x7922, 0, image, sizeof(image))
    assert(!RUN_BT() && s.queries == 2 && s.packets == 4 && s.enabled == 1 && s.waits == 1);
    unsigned total = s.calls;
    for (unsigned i = 1; i <= total; i++) {
        s = base; s.fail = i; assert(RUN_BT() == -77 && s.calls == i && !s.enabled);
    }
    s = base; s.skip = 1; assert(!RUN_BT() && s.queries == 2 && !s.packets && s.enabled);
    s = base; s.busy = 19; assert(!RUN_BT() && s.queries == 21 && s.waits == 20 && s.enabled);
    s = base; s.busy = 20; assert(RUN_BT() == MT7922_FW_BUSY && s.queries == 20 && s.waits == 19 && !s.packets && !s.reset);
    s = base; s.bad_reply = 1; assert(RUN_BT() == MT7922_FW_RESPONSE && s.packets == 1 && !s.enabled);
    s = base; assert(mt7922_bt_load(&bt_bus, 0x7925, 0, image, sizeof(image)) == MT7922_FW_CHIP && !s.calls);
    assert(mt7922_bt_load(&bt_bus, 0x7922, 1, image, sizeof(image)) == MT7922_FW_CHIP && !s.calls);
    assert(mt7922_bt_parse(image, 287, &s.b) == MT7922_FW_TRUNCATED);
    put_le32(image + 228, 287); assert(RUN_BT() == MT7922_FW_BOUNDS && !s.calls);
    put_le32(image + 228, 0xffffffff); assert(RUN_BT() == MT7922_FW_BOUNDS && !s.calls);
    put_le32(image + 44, 0xffffffff); assert(RUN_BT() == MT7922_FW_REGIONS && !s.calls);
#undef RUN_BT
    puts("PASS Bluetooth WMT framing, metadata skip, busy/ready/already-loaded, invalid maps and transport failures");
}

int main(int argc, char** argv) {
    wifi_tests(); bt_tests();
    /* ROM patch: header + 2 info sections + payloads */
    static uint8_t patch[96 + 2 * 64 + 300];
    memcpy(patch, "20260724143257a\n", 16); memcpy(patch + 16, "ALPS", 4); put_be32(patch + 20, 0x8a108a10); put_be32(patch + 24, 0xffffffff);
    put_be32(patch + 44, 2);
    for (unsigned i = 0; i < 2; i++) {
        uint8_t* s = patch + 96 + 64 * i;
        put_be32(s, 0x30002); put_be32(s + 4, 96 + 128 + 100 * i); put_be32(s + 8, 100); put_be32(s + 12, 0x900000 + 0x1000 * i); put_be32(s + 16, 100); put_be32(s + 20, i ? 0x8 : 0);
    }
    struct mt7922_patch_info p;
    assert(mt7922_patch_parse(patch, sizeof(patch), &p) == 0 && p.regions == 2 && !strcmp(p.build, "20260724143257a") && !strcmp(p.platform, "ALPS"));
    assert(p.hw_sw_ver == 0x8a108a10 && p.region[1].addr == 0x901000 && p.region[1].len == 100 && p.region[1].offset == 324 && p.region[1].sec_info == 8);
    assert(mt7922_patch_parse(patch, 95, &p) == MT7922_FW_TRUNCATED && mt7922_patch_parse(patch, 200, &p) == MT7922_FW_TRUNCATED);
    put_be32(patch + 96 + 64 + 16, 1000); assert(mt7922_patch_parse(patch, sizeof(patch), &p) == MT7922_FW_BOUNDS);          /* past the end */
    put_be32(patch + 96 + 64 + 16, 100); put_be32(patch + 96 + 4, 10); assert(mt7922_patch_parse(patch, sizeof(patch), &p) == MT7922_FW_BOUNDS);   /* inside the header */
    put_be32(patch + 96 + 4, 224); put_be32(patch + 96, 1); assert(mt7922_patch_parse(patch, sizeof(patch), &p) == MT7922_FW_SECTION_TYPE);
    put_be32(patch + 96, 2); put_be32(patch + 44, 0x10000); assert(mt7922_patch_parse(patch, sizeof(patch), &p) == MT7922_FW_REGIONS);
    puts("patch images passed");

    /* RAM code: 3 regions (one not downloaded), table, trailer */
    static uint8_t ram[600 + 3 * 40 + 36];
    uint8_t* table = ram + 600; uint8_t* trailer = table + 120;
    uint32_t lengths[3] = {200, 100, 300};
    for (unsigned i = 0; i < 3; i++) { put_le32(table + 40 * i + 16, 0x100000 * (i + 1)); put_le32(table + 40 * i + 20, lengths[i]); table[40 * i + 24] = i == 1 ? 0x40 : 0; }
    trailer[0] = 0x10; trailer[2] = 3; trailer[3] = 2; memcpy(trailer + 7, "____000000", 10); memcpy(trailer + 17, "20260724143402", 14);
    struct mt7922_ram_info r;
    assert(mt7922_ram_parse(ram, sizeof(ram), &r) == 0 && r.regions == 3 && r.payload == 600 && r.region[2].offset == 300 && r.region[1].feature == 0x40);
    assert(!strcmp(r.build, "20260724143402") && r.region[2].addr == 0x300000);
    put_le32(table + 40 * 2 + 20, 301); assert(mt7922_ram_parse(ram, sizeof(ram), &r) == MT7922_FW_BOUNDS); put_le32(table + 40 * 2 + 20, 300);
    trailer[2] = 200; assert(mt7922_ram_parse(ram, sizeof(ram), &r) == MT7922_FW_REGIONS); trailer[2] = 3;
    trailer[0] = 0x21; assert(mt7922_ram_parse(ram, sizeof(ram), &r) == MT7922_FW_CHIP); trailer[0] = 0x10;
    assert(mt7922_ram_parse(ram, 20, &r) == MT7922_FW_TRUNCATED);
    puts("RAM images passed");

    if (argc == 4) {                                                             /* the pinned linux-firmware images */
        uint64_t size; uint8_t* data = load(argv[1], &size);
        assert(mt7922_patch_parse(data, size, &p) == 0 && !strcmp(p.platform, "ALPS"));
        printf("real patch: build %s hw/sw %08x regions %u, first %u bytes at %08x\n", p.build, p.hw_sw_ver, p.regions, p.region[0].len, p.region[0].addr);
        uint64_t patch_size = size; uint8_t* rom = data;
        data = load(argv[2], &size);
        assert(mt7922_ram_parse(data, size, &r) == 0 && r.payload <= size);
        printf("real RAM code: chip %02x build %s regions %u payload %llu of %llu bytes\n", r.chip, r.build, r.regions, (unsigned long long)r.payload, (unsigned long long)size);
        struct wlan w = {.patch = rom, .ram = data, .p = p, .r = r, .acquire = 2, .released = 3};
        struct pci_sim pci = {.wlan = &w};
        pci_bus.context = &pci;
        assert(!mt7922_wifi_pcie_load(&pci_bus, rom, patch_size, data, size) && w.ready && w.release == 1);
        assert(w.chunks == 220 && w.entry == 0x91b000 && w.mode_count == 6);
        printf("pinned Wi-Fi image simulation: %u scatter packets, entry %08x\n", w.chunks, w.entry);
        free(rom); free(data);
        data = load(argv[3], &size);
        struct bt_sim s = {.image = data};
        bt_bus.context = &s;
        assert(!mt7922_bt_parse(data, size, &s.b));
        assert(!mt7922_bt_load(&bt_bus, 0x7922, 0, data, size) && s.enabled == 1);
        assert(s.queries == 2 && s.packets == 2069);
        printf("pinned BT image simulation: build %s, %u sections queried, %u packets\n", s.b.build, s.queries, s.packets);
        free(data);
    }
    puts("MT7922 FIRMWARE LAYOUT TESTS PASSED");
    return 0;
}
