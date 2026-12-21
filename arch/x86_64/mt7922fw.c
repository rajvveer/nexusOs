/* MediaTek MT7922 (RZ616) Wi-Fi and Bluetooth firmware.
 * Transport-independent. See docs/MT7922_FIRMWARE.md for interfaces and sources.
 *
 *   WIFI_MT7922_patch_mcu_1_1_hdr.bin  ROM patch: 96-byte big-endian header (build date, platform "ALPS",
 *                                      hw/sw version, patch version, descriptor with n_region), then n_region
 *                                      64-byte section headers (type 2 = info: target address, length, key
 *                                      index/encryption), each section's payload at its file offset.
 *   WIFI_RAM_CODE_MT7922_1.bin         WM RAM code: payload regions back to back from offset 0, then n_region
 *                                      40-byte little-endian region descriptors (address, length, feature set:
 *                                      bit 6 = not downloaded, bit 5 = start address override), then a 36-byte
 *                                      trailer (chip id 0x10, eco, n_region, format, version, build date).
 *
 *   BT_RAM_CODE_MT7922_1_1_hdr.bin    Little-endian section maps with WMT download descriptors.
 */
#include "mt7922fw.h"

static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint32_t le32(const uint8_t* p) { return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]; }
static void text(char* out, const uint8_t* in, unsigned length) {
    unsigned n = 0;
    for (unsigned i = 0; i < length && in[i] && in[i] != '\n'; i++) out[n++] = in[i] >= 0x20 && in[i] < 0x7F ? (char)in[i] : '?';
    out[n] = 0;
}

#define PATCH_HEADER 96U
#define PATCH_SECTION 64U
int mt7922_patch_parse(const uint8_t* data, uint64_t size, struct mt7922_patch_info* out) {
    if (!out) return MT7922_FW_ARGUMENT;
    if (size > 0xffffffffULL) return MT7922_FW_BOUNDS;
    if (!data || size < PATCH_HEADER) return MT7922_FW_TRUNCATED;
    text(out->build, data, 16); text(out->platform, data + 16, 4);
    out->hw_sw_ver = be32(data + 20); out->patch_ver = be32(data + 24);
    out->regions = be32(data + 32 + 12);                                          /* desc.n_region */
    if (!out->regions || out->regions > MT7922_PATCH_REGIONS) return MT7922_FW_REGIONS;
    if (size < PATCH_HEADER + (uint64_t)out->regions * PATCH_SECTION) return MT7922_FW_TRUNCATED;
    for (uint32_t i = 0; i < out->regions; i++) {
        const uint8_t* s = data + PATCH_HEADER + i * PATCH_SECTION;
        if ((be32(s) & 0xFFFF) != 2) return MT7922_FW_SECTION_TYPE;               /* PATCH_SEC_TYPE_INFO */
        uint32_t offset = be32(s + 4), length = be32(s + 16);                      /* offs, info.len */
        if (offset < PATCH_HEADER + out->regions * PATCH_SECTION || offset > size || length > size - offset) return MT7922_FW_BOUNDS;
        out->region[i].addr = be32(s + 12); out->region[i].len = length; out->region[i].offset = offset;   /* info.addr */
        out->region[i].sec_info = be32(s + 20);                                    /* info.sec_key_idx */
    }
    return 0;
}

#define RAM_TRAILER 36U
#define RAM_REGION 40U
int mt7922_ram_parse(const uint8_t* data, uint64_t size, struct mt7922_ram_info* out) {
    if (!out) return MT7922_FW_ARGUMENT;
    if (size > 0xffffffffULL) return MT7922_FW_BOUNDS;
    if (!data || size < RAM_TRAILER) return MT7922_FW_TRUNCATED;
    const uint8_t* t = data + size - RAM_TRAILER;
    out->chip = t[0]; out->eco = t[1]; out->regions = t[2]; out->format = t[3];
    text(out->version, t + 7, 10); text(out->build, t + 17, 15);
    if (out->chip != 0x10) return MT7922_FW_CHIP;
    if (!out->regions || out->regions > MT7922_RAM_REGIONS) return MT7922_FW_REGIONS;
    uint64_t table = (uint64_t)out->regions * RAM_REGION;
    if (size < RAM_TRAILER + table) return MT7922_FW_TRUNCATED;
    uint64_t payload_end = size - RAM_TRAILER - table, offset = 0;
    for (unsigned i = 0; i < out->regions; i++) {
        const uint8_t* r = t - table + (uint64_t)i * RAM_REGION;
        uint32_t length = le32(r + 20);
        if (length > payload_end - offset) return MT7922_FW_BOUNDS;
        out->region[i].addr = le32(r + 16); out->region[i].len = length; out->region[i].offset = (uint32_t)offset;
        out->region[i].feature = r[24]; out->region[i].type = r[25];
        offset += length;                                                         /* skipped (non-DL) regions still occupy space */
    }
    out->payload = offset;
    return 0;
}

/* Bluetooth uses the same header/table sizes as the WM patch but a different
 * byte order. The last map can describe metadata with no downloadable bytes. */
int mt7922_bt_parse(const uint8_t* data, uint64_t size, struct mt7922_bt_info* out) {
    if (!out) return MT7922_FW_ARGUMENT;
    if (size > 0xffffffffULL) return MT7922_FW_BOUNDS;
    if (!data || size < PATCH_HEADER) return MT7922_FW_TRUNCATED;
    text(out->build, data, 16); text(out->platform, data + 16, 4);
    out->regions = le32(data + 44);
    if (!out->regions || out->regions > MT7922_BT_REGIONS) return MT7922_FW_REGIONS;
    unsigned end = PATCH_HEADER + PATCH_SECTION * out->regions;
    if (size < end) return MT7922_FW_TRUNCATED;
    unsigned downloads = 0;
    for (unsigned i = 0; i < out->regions; i++) {
        const uint8_t* map = data + PATCH_HEADER + i * PATCH_SECTION;
        uint32_t off = le32(map + 4), stored = le32(map + 8), addr = le32(map + 12), len = le32(map + 16);
        if (len > stored || (stored && (off < end || off > size || stored > size - off)) ||
            (uint64_t)addr + len > 0x100000000ULL) return MT7922_FW_BOUNDS;
        if (len && (le32(map) & 0xffff) != 2) return MT7922_FW_SECTION_TYPE;
        out->region[i].offset = off; out->region[i].addr = addr; out->region[i].len = len;
        if (len) downloads++;
    }
    return downloads ? 0 : MT7922_FW_REGIONS;
}

static void encode32(uint8_t* p, uint32_t v) {
    for (unsigned i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static int checked(int result) { return result > 0 ? MT7922_FW_RESPONSE : result; }

enum { MCU_TARGET = 1, MCU_START = 2, MCU_POWER = 4, MCU_PATCH = 5, MCU_FINISH = 7, MCU_SEMAPHORE = 16, MCU_SCATTER = 0xee };
enum { PATCH_PRESENT = 1, PATCH_ACQUIRED = 2, PATCH_RELEASED = 3 };
#define NEED_RESPONSE 0x80000000U
#define CRYPT_RESET_IV 0x09U
#define SCRAMBLE 0x40U

static int send_region(const struct mt7922_wifi_bus* bus, const uint8_t* data, uint32_t addr, uint32_t len, uint32_t mode) {
    uint8_t init[12];
    encode32(init, addr); encode32(init + 4, len); encode32(init + 8, mode);
    uint8_t cmd = addr == 0x900000 || addr == 0x200000 ? MCU_PATCH : MCU_TARGET;
    int error = checked(bus->mcu(bus->context, cmd, init, sizeof(init)));
    while (!error && len) {
        unsigned chunk = len < 4096 ? len : 4096;
        error = checked(bus->mcu(bus->context, MCU_SCATTER, data, chunk));
        data += chunk; len -= chunk;
    }
    return error;
}

static int load_patch(const struct mt7922_wifi_bus* bus, const uint8_t* patch,
                      const struct mt7922_patch_info* info, const uint32_t* modes) {
    uint8_t acquire[4] = {1}, zero[4] = {0};
    int status = bus->mcu(bus->context, MCU_SEMAPHORE, acquire, sizeof(acquire));
    if (status == PATCH_PRESENT) return 0;
    if (status != PATCH_ACQUIRED) return status < 0 ? status : status == 0 ? MT7922_FW_BUSY : MT7922_FW_RESPONSE;
    int error = 0;
    for (unsigned i = 0; !error && i < info->regions; i++)
        error = send_region(bus, patch + info->region[i].offset, info->region[i].addr, info->region[i].len, modes[i]);
    if (!error) error = checked(bus->mcu(bus->context, MCU_FINISH, zero, sizeof(zero)));
    /* Release exactly once after acquisition, even if downloading failed. */
    status = bus->mcu(bus->context, MCU_SEMAPHORE, zero, sizeof(zero));
    if (error) return error;
    return status == PATCH_RELEASED ? 0 : status < 0 ? status : MT7922_FW_RESPONSE;
}

int mt7922_wifi_load(const struct mt7922_wifi_bus* bus, const uint8_t* patch, uint64_t patch_size,
                     const uint8_t* ram, uint64_t ram_size) {
    if (!bus || !bus->mcu || !bus->wait) return MT7922_FW_ARGUMENT;
    struct mt7922_patch_info p;
    struct mt7922_ram_info r;
    int error = mt7922_patch_parse(patch, patch_size, &p);
    if (error) return error;
    error = mt7922_ram_parse(ram, ram_size, &r);
    if (error) return error;
    /* Fail before the first callback, including for errors in the last region. */
    uint32_t modes[MT7922_PATCH_REGIONS], entry = 0;
    if (be32(patch + 16) != 0x414c5053) return MT7922_FW_CHIP; /* ALPS */
    for (unsigned i = 0; i < p.regions; i++) {
        uint32_t info = p.region[i].sec_info;
        if (!p.region[i].len || (uint64_t)p.region[i].addr + p.region[i].len > 0x100000000ULL) return MT7922_FW_BOUNDS;
        modes[i] = NEED_RESPONSE;
        if (info == 0xffffffffU || !(info >> 24)) continue;
        if ((info >> 24) == 1) modes[i] |= CRYPT_RESET_IV | ((info & 3) << 1);
        else if ((info >> 24) == 2) modes[i] |= CRYPT_RESET_IV | SCRAMBLE;
        else return MT7922_FW_MODE;
    }
    unsigned downloads = 0;
    for (unsigned i = 0; i < r.regions; i++) {
        if (r.region[i].feature & 0x40) continue;
        if (!r.region[i].len || (uint64_t)r.region[i].addr + r.region[i].len > 0x100000000ULL) return MT7922_FW_BOUNDS;
        if (r.region[i].feature & 0x20) entry = r.region[i].addr;
        downloads++;
    }
    if (!downloads) return MT7922_FW_REGIONS;
    uint8_t power[4] = {1}, start[8];
    error = checked(bus->mcu(bus->context, MCU_POWER, power, sizeof(power)));
    if (!error) error = checked(bus->wait(bus->context, MT7922_POWER_ON, 1000));
    if (!error) error = load_patch(bus, patch, &p, modes);
    for (unsigned i = 0; !error && i < r.regions; i++) {
        unsigned feature = r.region[i].feature;
        if (feature & 0x40) continue;
        uint32_t mode = NEED_RESPONSE | (feature & 6);
        if (feature & 1) mode |= CRYPT_RESET_IV;
        if (feature & 16) mode |= SCRAMBLE;
        error = send_region(bus, ram + r.region[i].offset, r.region[i].addr, r.region[i].len, mode);
    }
    if (error) return error;
    encode32(start, entry != 0); encode32(start + 4, entry);
    error = checked(bus->mcu(bus->context, MCU_START, start, sizeof(start)));
    return error ? error : checked(bus->wait(bus->context, MT7922_N9_READY, 1500));
}

enum { WMT_PATCH = 1, WMT_ENABLE = 6, WMT_MAX = 250, WMT_RETRIES = 20 };
static int wmt(const struct mt7922_bt_bus* bus, uint8_t op, uint8_t flag, const uint8_t* payload, unsigned size) {
    uint8_t frame[8 + WMT_MAX] = {0x6f, 0xfc, (uint8_t)(5 + size), 1, op, (uint8_t)(1 + size), 0, flag};
    for (unsigned i = 0; i < size; i++) frame[8 + i] = payload[i];
    return bus->wmt(bus->context, frame, 8 + size);
}
static int bt_section(const struct mt7922_bt_bus* bus, const uint8_t* map, const uint8_t* data, uint32_t len) {
    uint8_t query[53] = {0}; /* legacy mode plus the section-specific part of the map */
    for (unsigned i = 0; i < 52; i++) query[1 + i] = map[12 + i];
    for (unsigned attempt = 1; ; attempt++) {
        int status = wmt(bus, WMT_PATCH, 0, query, sizeof(query));
        if (status == 2) return 0; /* another function already supplied this section */
        if (status == 0) break;
        if (status != 1) return checked(status);
        if (attempt == WMT_RETRIES) return MT7922_FW_BUSY;
        int error = checked(bus->delay_ms(bus->context, 100));
        if (error) return error;
    }
    for (uint32_t sent = 0; sent < len; ) {
        unsigned chunk = len - sent > WMT_MAX ? WMT_MAX : len - sent;
        /* On 79xx START takes priority even for a single-packet section. */
        uint8_t flag = !sent ? 1 : chunk == len - sent ? 3 : 2;
        int status = wmt(bus, WMT_PATCH, flag, data + sent, chunk);
        if (status != 0 && status != 2) return checked(status);
        sent += chunk;
    }
    return 0;
}
int mt7922_bt_load(const struct mt7922_bt_bus* bus, uint32_t chip_id, uint32_t fw_version,
                   const uint8_t* image, uint64_t size) {
    if (!bus || !bus->wmt || !bus->delay_ms || !bus->write_uhw) return MT7922_FW_ARGUMENT;
    if (chip_id != 0x7922 || (fw_version & 0xff)) return MT7922_FW_CHIP; /* _1_1_hdr.bin */
    struct mt7922_bt_info b;
    int error = mt7922_bt_parse(image, size, &b);
    if (error) return error;
    if (be32(image + 16) != 0x414c5053) return MT7922_FW_CHIP;
    for (unsigned i = 0; i < b.regions; i++) {
        if (!b.region[i].len) continue;
        error = bt_section(bus, image + PATCH_HEADER + PATCH_SECTION * i, image + b.region[i].offset, b.region[i].len);
        if (error) return error;
    }
    error = checked(bus->delay_ms(bus->context, 100));
    if (!error) error = checked(bus->write_uhw(bus->context, 0x74011890, 0x00010001));
    const uint8_t enable = 1;
    return error ? error : checked(wmt(bus, WMT_ENABLE, 0, &enable, 1));
}

/* MT7922 PCIe uses the MT7921 queue layout. The MCU port queue encoded in the
 * TXD is separate from the WFDMA ring index. FWDL packets carry no MCU TXD. */
struct pcie_download { const struct mt7922_pcie_bus* bus; unsigned sequence; };
static int pcie_wait(void* context, enum mt7922_wifi_state state, unsigned timeout) {
    const struct mt7922_pcie_bus* bus = ((struct pcie_download*)context)->bus;
    return bus->wait(bus->context, state, timeout);
}
static int pcie_mcu(void* context, uint8_t command, const uint8_t* payload, unsigned length) {
    struct pcie_download* dl = context;
    const struct mt7922_pcie_bus* bus = dl->bus;
    dl->sequence = dl->sequence % 15 + 1;
    if (command == MCU_SCATTER) return checked(bus->submit(bus->context, 16, payload, length, 2000));
    uint8_t packet[64 + 12] = {0};
    if (length > sizeof(packet) - 64) return MT7922_FW_BOUNDS;
    encode32(packet, 0x41000000U | (64 + length)); /* MCU queue 0x20, command format 2 */
    encode32(packet + 4, 0x80010000U); /* long format, command header */
    packet[32] = (uint8_t)(32 + length);
    packet[35] = 0x80; /* PQ ID */
    packet[36] = command; packet[37] = 0xa0; packet[38] = 3; packet[39] = (uint8_t)dl->sequence;
    for (unsigned i = 0; i < length; i++) packet[64 + i] = payload[i];
    int error = checked(bus->submit(bus->context, 17, packet, length + 64, 2000));
    if (error || command == MCU_POWER) return error;
    uint64_t start = bus->clock_ms(bus->context);
    for (unsigned i = 0; i < 256; i++) {
        uint64_t elapsed = bus->clock_ms(bus->context) - start;
        if (elapsed >= 2000) break;
        uint8_t rx[36];
        int n = bus->receive(bus->context, rx, 2000 - (unsigned)elapsed);
        if (n < 0) return n;
        if (n < 36) return MT7922_FW_RESPONSE;
        if (rx[29] != dl->sequence) continue; /* stale response or asynchronous event */
        return command == MCU_SEMAPHORE || command == MCU_FINISH ? rx[32] : 0;
    }
    return -110;
}
int mt7922_wifi_pcie_load(const struct mt7922_pcie_bus* bus, const uint8_t* patch, uint64_t patch_size,
                          const uint8_t* ram, uint64_t ram_size) {
    if (!bus || !bus->submit || !bus->receive || !bus->wait || !bus->clock_ms) return MT7922_FW_ARGUMENT;
    struct pcie_download dl = {bus, 0};
    const struct mt7922_wifi_bus adapter = {&dl, pcie_mcu, pcie_wait};
    return mt7922_wifi_load(&adapter, patch, patch_size, ram, ram_size);
}
