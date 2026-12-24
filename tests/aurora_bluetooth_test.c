/* Feed synthetic BlueZ management messages into the production page.
 * No system Bluetooth API or local hardware involved. */
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <assert.h>
#define BT_PAGE_TEST 1
#define SOCK_CLOEXEC 0x80000
#define SOCK_NONBLOCK 0x800
#define SOCK_RAW 3
struct sockaddr;
static uint8_t sent[64];
static int fake_socket(int a, int b, int c) { assert(a == 31 && b == (SOCK_CLOEXEC | SOCK_NONBLOCK | SOCK_RAW) && c == 1); return 9; }
static int fake_bind(int sock, const struct sockaddr* a, int n) {
    assert(sock == 9 && n == 6 && !memcmp(a, "\x1f\x00\xff\xff\x03\x00", 6));
    return 0;
}
static void fake_close(int sock) { assert(sock == 9); }
static int fake_read(int sock, void* buf, int n) { assert(sock == 9 && buf && n >= 289); errno = EAGAIN; return -1; }
static int fake_write(int sock, const void* buf, unsigned n) {
    assert(sock == 9 && n >= 6 && n <= 30);
    memcpy(sent, buf, n);
    assert(sent[4] == n - 6 && sent[5] == 0);
    return (int)n;
}
#include "aurora_bt_push_sim.h"
#include "../arch/x86_64/aurora_bluetooth.c"
/* The toolkit: every control the page draws is written down and has to lie inside the page. Off controls take no press. */
enum { PAGE_W = 608 };
uint32_t ui_accent = 0x0A84FF;
static struct { int id; bool off; } controls[256]; static int control_count, secret_shown;
static void inside(int x, int y, int w, int h) { assert(x >= 0 && x + w <= PAGE_W && y >= 0 && w > 0 && h > 0); }
static void control(int id, int x, int y, int w, int h, int flags) {
    inside(x, y, w, h); assert(UI_KIND(id) && control_count < 256); controls[control_count].id = id; controls[control_count++].off = flags & UI_OFF;
}
static void words(int x, const char* s, int size) { assert(x >= 0 && x <= PAGE_W && s && size > 0); if (bt.digits[0] && !strcmp(s, bt.digits)) secret_shown++; }
int ui_txt(int x, int cy, const char* s, int px, int bold, uint32_t color) { (void)cy; (void)bold; (void)color; words(x, s, px); return x; }
void ui_txt_c(int x, int cy, const char* s, int px, int bold, uint32_t color) { ui_txt(x, cy, s, px, bold, color); }
void ui_txt_r(int x, int cy, const char* s, int px, int bold, uint32_t color) { ui_txt(x, cy, s, px, bold, color); }
int ui_txt_fit(int x, int cy, int w, const char* s, int px, int bold, uint32_t color) { assert(w > 0 && x + w <= PAGE_W); return ui_txt(x, cy, s, px, bold, color); }
int ui_txt_w(const char* s, int px, int bold) { (void)bold; return (int)strlen(s) * px / 2; }
int ui_button_w(const char* label, int glyph) { return (int)strlen(label) * 7 + (glyph ? 54 : 32); }
void ui_glyph(int glyph, int x, int y, int size, uint32_t color) { (void)color; assert(glyph); inside(x, y, size, size); }
void ui_card(int x, int y, int w, int h) { inside(x, y, w, h); }
void ui_box(int x, int y, int w, int h, int r, uint32_t color) { (void)r; (void)color; inside(x, y, w, h); }
void ui_tint(int x, int y, int w, int h, int r, uint32_t color, int alpha) { (void)r; (void)color; (void)alpha; inside(x, y, w, h); }
void ui_stroke_color(int x, int y, int w, int h, int r, uint32_t color, int alpha) { (void)r; (void)color; (void)alpha; inside(x, y, w, h); }
void ui_progress(int x, int y, int w, int h, int permille, uint32_t color) { (void)color; inside(x, y, w, h); assert(permille >= 0 && permille <= 1000); }
void ui_empty(int x, int cy, int glyph, const char* title, const char* text) { (void)cy; assert(glyph && title); words(x, text, 1); }
void ui_note_button(int x, int y, int w, int h, const char* label) { inside(x, y, w, h); words(x, label, 1); }
bool ui_over(int id) { (void)id; return false; }
void ui_hot(int id, int x, int y, int w, int h) { control(id, x, y, w, h, 0); }
void ui_row(int id, int x, int y, int w, int h, bool selected) { (void)selected; control(id, x, y, w, h, 0); }
void ui_switch(int id, int x, int y, bool on, int flags) { (void)on; control(id, x, y, 38, 22, flags); }
void ui_button(int id, int x, int y, int w, int h, const char* label, int glyph, int flags) { (void)glyph; words(x, label, 1); control(id, x, y, w, h, flags); }
int set_head(int x, int y, int w, const char* title, const char* text) { (void)text; inside(x, y, w, 1); words(x, title, 1); return y + 30; }
void set_row(int x, int y, int w, int h, const char* label, const char* detail, int room) { inside(x, y, w, h); assert(room >= 0 && room < w); words(x, label, 1); words(x, detail, 1); }
void set_line(int x, int y, int w) { inside(x, y, w, 1); }
int set_note(int x, int y, int w, int glyph, uint32_t color, const char* text) { (void)color; assert(glyph); inside(x, y, w, 1); words(x, text, 1); return y + 40; }
void set_badge(int x, int y, int size, int glyph, uint32_t color) { (void)color; assert(glyph); inside(x, y, size, size); }
static uint64_t clock_ms;
uint64_t app_ms(void) { return clock_ms; }
static const struct settings_page* const page = &settings_bluetooth;

static bool tick_at(uint64_t ms) { clock_ms = ms; return page->tick(); }
static bool available(int id) {
    control_count = 0; int bottom = page->draw(0, 0, PAGE_W); assert(bottom > 0);
    for (int i = 0; i < control_count; i++) if (controls[i].id == id) return !controls[i].off;
    return false;
}
static void press(int id) { assert(available(id)); page->click(id, 0, 0); page->draw(0, 0, PAGE_W); }
static void click_action(int a) { press(UI_ID(a, 0)); }
static void event(unsigned code, unsigned idx, const uint8_t* data, unsigned n) {
    uint8_t packet[512] = {(uint8_t)code,0,(uint8_t)idx,(uint8_t)(idx >> 8),(uint8_t)n,(uint8_t)(n >> 8)};
    assert(n <= sizeof(packet)-6);
    if (n) memcpy(packet + 6, data, n);
    receive_event(packet, n + 6);
}
static void done(unsigned op, unsigned status, const uint8_t* q, unsigned n) {
    assert(u16(sent) == op && u16(sent + 2) == bt.index);
    uint8_t payload[400] = {(uint8_t)op, 0, (uint8_t)status};
    if (n) memcpy(payload+3, q, n);
    event(status ? 2 : 1, bt.index, payload, n+3);
}

/* Synthetic OPP receiver. Fragment SDP in two separate transactions and
 * split every OBEX stream response into single-byte reads. */
static void outgoing(unsigned opcode) {
    for (int i = 0; i < 300 && push.stage && push.tx_sent < push.tx_size; i++) tick_at(now + 1);
    assert(wire_len && wire[0] == opcode);
    if (opcode == 6) assert(push_be16(wire + 3) == wire_len - 5);
    else assert(push_be16(wire + 1) == wire_len);
}
static void respond(const uint8_t* bytes, unsigned n) {
    assert(reply_pos == reply_len && n <= sizeof(from_peer));
    memcpy(from_peer, bytes, n);
    reply_len = n; reply_pos = 0; wire_len = 0;
    for (int i = 0; i < 300 && reply_pos < reply_len; i++) tick_at(now + 1);
    assert(reply_pos == reply_len);
}
static void start_file(void) {
    click_action(FILES);
    assert(push.count == 1 && push.chosen < 0 && !strcmp(push.files[0].name, "File.txt"));
    assert(!available(UI_ID(FILE_SEND, 0)));
    press(UI_ID(FILE_ROW, 0));
    assert(push.chosen == 0);
    click_action(FILE_SEND);
}
static void discover(void) {
    static const uint8_t record[] = {
        0x35,24, 0x35,22, 9,0,4, 0x35,17,
        0x35,3,0x19,1,0, 0x35,5,0x19,0,3,8,12, 0x35,3,0x19,0,8
    };
    for (unsigned n = 0; n < sizeof(record); n++) assert(!push_channel(record, n));
    assert(push_channel(record, sizeof(record)) == 12);
    uint8_t bad[sizeof(record)]; memcpy(bad, record, sizeof(record));
    bad[20] = 31; assert(!push_channel(bad, sizeof(bad)));
    bad[20] = 2; bad[25] = 3; assert(!push_channel(bad, sizeof(bad)));
    outgoing(6);
    assert(wire_len == 18 && wire[3] == 0 && wire[4] == 13 && wire[8] == 0x11 && wire[9] == 5);
    uint8_t fragment[22] = {7,0,1,0,17,0,13};
    memcpy(fragment + 7, record, 13);
    fragment[20] = 1; fragment[21] = 0x42;
    respond(fragment, 22);
    outgoing(6);
    assert(wire_len == 19 && wire[2] == 2 && wire[17] == 1 && wire[18] == 0x42);
    fragment[2] = 2; fragment[4] = 16; fragment[20] = 0;
    memcpy(fragment + 7, record + 13, 13);
    respond(fragment, 21);
}
static void no_open_files(void) {
    for (int s = 10; s < 20; s++) assert(!opened[s]);
    assert(push.stage == PUSH_IDLE);
}
static void transfer_tests(void) {
    uint8_t classic[13] = {1,2,3,4,5,6,0};
    event(11, 2, classic, 13);
    press(UI_ID(PEER, 2));
    assert(selection() && selection()->connected && !selection()->id[6]);
    replaced = 1;
    start_file();
    no_open_files();
    assert(!sdp_count && bt.error);
    replaced = 0;
    deny_security = 1;
    start_file();
    discover();
    assert(!source_offset && !wire_len && bt.error);
    no_open_files();
    deny_security = 0;
    start_file();
    discover();
    outgoing(0x80);
    assert(wire_len == 7 && !source_offset && push_be16(wire + 5) == 4096);
    uint8_t hello[] = {0xa0,0,12,0x10,0,0,255,0xcb,1,2,3,4};
    respond(hello, sizeof(hello));
    unsigned received = 0;
    while (received < source_size) {
        int last = push.stage == PUSH_LAST;
        outgoing(last ? 0x82 : 2);
        assert(wire_len <= 255 && !memcmp(wire+3, hello+7, 5));
        unsigned at = 8;
        if (!received) {
            assert(wire[at] == 1 && push_be16(wire + at + 1) == 21);
            const char file[] = "File.txt";
            for (unsigned i = 0; i < sizeof(file); i++) assert(push_be16(wire + 11 + 2*i) == (unsigned)file[i]);
            at += 21;
            assert(wire[at] == 0xc3 && !push_be16(wire + at + 1) && push_be16(wire + at + 3) == source_size);
            at += 5;
        }
        assert(wire[at] == (last ? 0x49 : 0x48) && push_be16(wire + at + 1) == wire_len - at);
        for (unsigned i = at + 3; i < wire_len; i++) assert(wire[i] == (uint8_t)(received++));
        assert(push.sent < received);
        respond((uint8_t[]){last ? 0xa0 : 0x90,0,3}, 3);
    }
    assert(received == source_size && push.sent == received);
    outgoing(0x81);
    assert(!bt.error && strstr(bt.message, "accepted") && wire_len == 8);
    wire_len = 0; no_open_files();
    start_file(); discover(); outgoing(0x80);
    respond((uint8_t[]){0xa0,0,7,0x10,0,0,254}, 7);
    assert(bt.error && !source_offset); no_open_files();
    source_size = 0;
    start_file(); discover(); outgoing(0x80);
    respond(hello, sizeof(hello)); outgoing(0x82);
    assert(wire[wire_len - 3] == 0x49 && wire[wire_len - 1] == 3);
    respond((uint8_t[]){0xc3,0,3}, 3);
    assert(bt.error && !strstr(bt.message, "accepted")); no_open_files();
    start_file(); click_action(FILE_CANCEL); no_open_files();
    start_file(); outgoing(6);
    respond((uint8_t[]){7,0,2,0,3,0,0,0}, 8); /* wrong transaction */
    assert(bt.error && !source_offset); no_open_files();
    start_file(); discover(); outgoing(0x80);
    respond((uint8_t[]){0xa0,0x10,1}, 3); /* oversized stream frame */
    assert(bt.error && !source_offset); no_open_files();
    start_file(); discover(); outgoing(0x80);
    respond((uint8_t[]){0xa0,0,8,0x10,0,1,0,0xcb}, 8); /* truncated connection ID */
    assert(bt.error && !source_offset); no_open_files();
    start_file(); discover(); outgoing(0x80);
    respond(hello, sizeof(hello)); outgoing(0x82);
    respond((uint8_t[]){0xa0,0,2}, 3); /* malformed final acknowledgement */
    assert(bt.error && !strstr(bt.message, "accepted")); no_open_files();
    start_file();
    tick_at(now + 61000);
    assert(bt.error); no_open_files();
    puts("PASS Object Push: selection, SDP continuation, secure RFCOMM, OBEX, rejection and cleanup");
}

int main(void) {
    clock_ms = 1; page->enter();
    assert(!tick_at(2));
    uint8_t idx[4] = {1,0,2,0}, info[280] = {0}, flags[4] = {192};
    done(INDEX_LIST, 0, idx, 4);
    info[0] = 7; info[9] = 193; info[10] = 10; info[13] = 128;
    done(INFO, 0, info, 280);
    click_action(TOGGLE);
    done(SSP, 20, NULL, 0);
    assert(bt.error && !bt.enabling && !bt.pending && !(bt.settings & POWERED));
    click_action(TOGGLE);
    done(SSP, 0, flags, 4);
    flags[1] = 2;
    done(LE, 0, flags, 4);
    flags[1] = 10;
    done(SECURE, 0, flags, 4);
    flags[0] |= 1;
    done(POWER, 0, flags, 4);
    click_action(SEARCH);
    assert(sent[6] == 7);
    uint8_t scan[2] = {7,1}, adv[20] = {1,2,3,4,5,6,2,210,0,0,0,0,6,0,5,9,'T','e','s','t'};
    event(19, 2, scan, 2);
    done(SCAN, 0, scan, 1);
    event(18, 3, adv, 20);
    for (unsigned n = 0; n < 20; n++) event(18, 2, adv, n);
    assert(!bt.count);
    event(18, 2, adv, 20);
    adv[14] = 240;
    event(18, 2, adv, 20);
    assert(bt.count == 1 && !strcmp(bt.peers[0].name,"Test") && bt.peers[0].rssi == -46);
    adv[6] = 1;
    event(18, 2, adv, 20);
    assert(bt.count == 2);
    scan[1] = 0;
    event(19, 2, scan, 2);
    press(UI_ID(PEER, 0));
    click_action(LINK);
    assert(sent[12] == 2 && sent[13] == 4);
    uint8_t prompt[13] = {1,2,3,4,5,6,1,0,0x40,0xe2,1,0,0};
    event(15, 2, prompt, 12);
    assert(!bt.prompt);
    prompt[6] = 2;
    event(15, 2, prompt, 12);
    assert(bt.prompt == CONFIRM && strstr(bt.message, "123456"));
    click_action(SEND);
    done(CONFIRM, 0, prompt, 7);
    assert(!bt.peers[0].paired && !bt.peers[0].connected);
    memset(prompt + 7, 0, 6);
    event(11, 2, prompt, 13);
    assert(bt.peers[0].connected && !bt.peers[0].paired);
    sent[0] = PAIR;
    done(PAIR, 0, prompt, 7);
    assert(bt.peers[0].paired);
    click_action(LINK);
    done(DISCONNECT, 0, prompt, 7);
    assert(!bt.peers[0].connected);
    click_action(ERASE);
    done(FORGET, 0, prompt, 7);
    assert(!bt.peers[0].paired);
    click_action(LINK);
    event(16, 2, prompt, 7);
    for (const char* k = "00x045"; *k; k++) assert(page->key((uint32_t)*k, 0, (char[2]){*k, 0}));
    assert(!available(UI_ID(SEND, 0)) && secret_shown);   /* five digits are not enough */
    page->key(XKB_KEY_Return, 0, "\r");
    assert(bt.pending == PAIR && !strcmp(bt.digits, "00045"));
    page->key('7', 0, "7"); page->key(XKB_KEY_BackSpace, 0, "\b"); page->key('6', 0, "6");
    click_action(SEND);
    assert(u32(sent+13) == 456 && !bt.digits[0]);
    done(PASSKEY, 0, prompt, 7);
    click_action(ABORT);
    done(CANCEL, 0, prompt, 7);
    sent[0] = PAIR;
    done(PAIR, 16, prompt, 7);
    assert(!bt.pairing && !bt.pending);
    transfer_tests();
    for (int i = 0; i < 100; i++) { adv[0] = (uint8_t)i; event(18, 2, adv, 20); }
    assert(bt.count == MAX_PEERS);
    for (int i = 0; i < bt.count; i++) assert(available(UI_ID(PEER, i)));   /* the page scrolls, every device is on it */
    press(UI_ID(PEER, MAX_PEERS - 1)); assert(bt.selected == MAX_PEERS - 1);
    event(5, 2, NULL, 0);
    assert(!bt.count && !bt.ready && bt.selected == -1);
    done(INDEX_LIST, 0, (uint8_t[2]){0}, 2);
    click_action(RETRY);
    assert(tick_at(now + 40000));
    page->leave();
    puts("PASS Aurora Bluetooth management simulation");
    return 0;
}
