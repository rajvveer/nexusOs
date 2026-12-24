/* Settings > Bluetooth. HCI management and outbound Bluetooth Classic Object Push.
 * The socket is nonblocking. The main loop drains bounded batches, even
 * while waiting for a controller command or an out-of-band confirmation.
 * Protocol: https://bluez.readthedocs.io/en/latest/mgmt-api/ and bt_mgmt.c. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef BT_PAGE_TEST
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <xkbcommon/xkbcommon-keysyms.h>
#include "aurora_host.h"
#include "aurora_settings.h"
#include "aurora_ui.h"

enum { INDEX_LIST = 3, INFO = 4, POWER = 5, SSP = 11, LE = 13,
       DISCONNECT = 20, CONNECTIONS = 21, PIN = 22, PAIR = 25, CANCEL = 26, FORGET = 27,
       CONFIRM = 28, PASSKEY = 30, SCAN = 35, STOP = 36, SECURE = 45 };
enum { POWERED = 1, HAS_SSP = 64, CLASSIC = 128, HAS_LE = 512, HAS_SC = 2048 };
enum { NO_INDEX = 65535, MAX_PEERS = 64 };
struct peer {
    uint8_t id[7];                 /* address plus transport/address type */
    char name[36];
    bool connected, paired, unavailable;
    int rssi;
};
struct page {
    unsigned index, supported, settings, pending, prompt, scan;
    uint8_t local[6];
    struct peer peers[MAX_PEERS];
    int count, selected;
    bool ready, pairing, enabling, error;
    char message[96], digits[17];
    unsigned min_digits;
    uint64_t deadline;
};
static struct page bt;
static int fd = -1;
static uint64_t now;
static unsigned u16(const uint8_t* p) { return p[0] | (unsigned)p[1] << 8; }
static unsigned u32(const uint8_t* p) { return u16(p) | u16(p + 2) << 16; }
static void note(const char* message, bool error) {
    snprintf(bt.message, sizeof(bt.message), "%s", message);
    bt.error = error;
}
#include "aurora_bt_push.h"
static void reset_page(void) {
    push_end(NULL, false);
    memset(&bt, 0, sizeof(bt));
    bt.index = NO_INDEX;
    bt.selected = -1;
}
static struct peer* peer_for(const uint8_t* id, bool create) {
    if (id[6] > 2) return NULL;
    for (int i = 0; i < bt.count; i++) if (!memcmp(bt.peers[i].id, id, 7)) return &bt.peers[i];
    if (!create || bt.count == MAX_PEERS) return NULL;
    struct peer* p = &bt.peers[bt.count++];
    *p = (struct peer){.rssi = 127};
    memcpy(p->id, id, 7);
    return p;
}
static struct peer* selection(void) {
    return bt.selected >= 0 && bt.selected < bt.count ? &bt.peers[bt.selected] : NULL;
}
static void parse_name(struct peer* p, const uint8_t* eir, unsigned n) {
    while (n >= 2 && eir[0] && eir[0] < n) {
        unsigned length = eir[0];
        if (length > 1 && (eir[1] == 9 || (eir[1] == 8 && !p->name[0]))) {
            unsigned k = 0;
            for (; k + 1 < length && k + 1 < sizeof(p->name); k++) {
                uint8_t b = eir[2 + k];
                p->name[k] = b >= 32 && b < 127 ? (char)b : '?';
            }
            p->name[k] = 0;
        }
        eir += length + 1;
        n -= length + 1;
    }
}
static bool send_command(unsigned op, const uint8_t* data, unsigned n) {
    uint8_t m[30] = {(uint8_t)op, 0, (uint8_t)bt.index, (uint8_t)(bt.index >> 8), (uint8_t)n, 0};
    if (n > sizeof(m) - 6 || fd < 0) return false;
    if (n) memcpy(m + 6, data, n);
    if (write(fd, m, n + 6) != (int)(n + 6)) {
        note("Could not send the Bluetooth request.", true);
        bt.enabling = false;
        return false;
    }
    if (op == PAIR) bt.pairing = true;
    bt.pending = op;
    bt.deadline = now + (bt.pairing ? 65000 : 20000);
    return true;
}
static void set_option(unsigned op, bool value) {
    uint8_t v = value;
    send_command(op, &v, 1);
}
/* Enable only supported host features before powering on. No incoming
 * discoverability, advertising or global pairing policy is changed. */
static void enable_next(void) {
    unsigned missing = bt.supported & ~bt.settings;
    if (missing & HAS_SSP) set_option(SSP, true);
    else if (missing & HAS_LE) set_option(LE, true);
    else if (missing & HAS_SC) set_option(SECURE, true);
    else { bt.enabling = false; set_option(POWER, true); }
}
static void finish_pair(void) {
    bt.pairing = false;
    bt.prompt = 0;
    memset(bt.digits, 0, sizeof(bt.digits));
}
static void update_settings(unsigned settings) {
    bt.settings = settings;
    if (!(settings & POWERED)) {
        push_end(NULL, false);
        bt.scan = bt.count = 0;
        bt.selected = -1;
        finish_pair();
    }
}
static void failure(unsigned status) {
    switch (status) {
    case 4: note("Could not connect. Check that the device is in range.", true); break;
    case 5: note("Authentication failed. Check the code and retry.", true); break;
    case 6: note("This device has no saved pairing.", true); break;
    case 8: note("The Bluetooth request timed out.", true); break;
    case 10: note("Bluetooth is busy. Try again shortly.", true); break;
    case 16: note("Pairing cancelled.", false); break;
    case 20: note("Bluetooth control requires network administration rights.", true); break;
    default:
        snprintf(bt.message, sizeof(bt.message), "Bluetooth request failed (status %u).", status);
        bt.error = true;
    }
}
static void command_result(unsigned op, unsigned status, const uint8_t* q, unsigned n) {
    if (op != bt.pending && !(op == PAIR && bt.pairing)) return;
    struct peer* p = selection();
    if ((op == PAIR || op == DISCONNECT || op == FORGET) && (!status || n)) {
        if (!p || n != 7 || memcmp(q, p->id, 7)) return;
    }
    bt.pending = 0;
    if (op == PAIR) finish_pair();
    if (status) {
        bt.enabling = false;
        if (bt.pairing) bt.pending = PAIR;
        failure(status);
        return;
    }
    switch (op) {
    case INDEX_LIST:
        if (n < 2 || n != 2 + 2 * u16(q)) break;
        if (u16(q)) { bt.index = u16(q + 2); send_command(INFO, NULL, 0); }
        else note("No Bluetooth adapter detected.", false);
        break;
    case INFO:
        if (n != 280) break;
        memcpy(bt.local, q, 6);
        bt.supported = u32(q + 9);
        bt.ready = true;
        update_settings(u32(q + 13));
        note("", false);
        if (bt.settings & POWERED) send_command(CONNECTIONS, NULL, 0);
        break;
    case POWER: case SSP: case LE: case SECURE:
        if (n != 4) break;
        update_settings(u32(q));
        if (bt.enabling) {
            unsigned bit = op == SSP ? HAS_SSP : op == LE ? HAS_LE : HAS_SC;
            if (!(bt.settings & bit)) { bt.enabling = false; failure(12); break; }
            enable_next();
        } else note("", false);
        break;
    case CONNECTIONS:
        if (n < 2 || n != 2 + 7 * u16(q)) break;
        for (unsigned i = 0; i < u16(q); i++) {
            struct peer* c = peer_for(q + 2 + i * 7, true);
            if (c) c->connected = true;
        }
        break;
    case PAIR: p->paired = true; note("Paired. Check the device row for link status.", false); break;
    case DISCONNECT: p->connected = false; note("Disconnected.", false); break;
    case FORGET: p->paired = false; note("Pairing removed.", false); break;
    case STOP: bt.scan = 0; break;
    }
    if (bt.pairing && !bt.pending) bt.pending = PAIR;
}
static void receive_event(const uint8_t* m, unsigned len) {
    if (len < 6 || u16(m + 4) != len - 6) return;
    unsigned event = u16(m), index = u16(m + 2), n = len - 6;
    const uint8_t* q = m + 6;
    if ((event == 4 && bt.index == NO_INDEX && !bt.pending) || (event == 5 && bt.index == index)) {
        reset_page();
        send_command(INDEX_LIST, NULL, 0);
        return;
    }
    if (index != bt.index) return;
    if ((event == 1 || event == 2) && n >= 3) { command_result(u16(q), q[2], q + 3, n - 3); return; }
    if (!bt.ready) return;
    if (event == 6 && n == 4) { update_settings(u32(q)); return; }
    if (!(bt.settings & POWERED)) return;
    if (event == 19 && n == 2) { bt.scan = q[1] ? q[0] : 0; return; }
    if (n < 7) return;
    if (event == 18 || event == 11) {
        unsigned head = event == 18 ? 14 : 13;
        if (n < head || u16(q + head - 2) != n - head) return;
        struct peer* p = peer_for(q, true);
        if (!p) return;
        if (event == 11) p->connected = true;
        else { p->rssi = (int8_t)q[7]; p->unavailable = (q[8] & 4) != 0; }
        parse_name(p, q + head, n - head);
        return;
    }
    struct peer* p = peer_for(q, false);
    if (!p) return;
    if (event == 12) p->connected = false;
    if (event == 22) p->paired = false;
    if (event == 22 && push.stage && !q[6] && !memcmp(push.remote, q, 6))
        push_end("Pairing removed. Transfer cancelled.", true);
    if (!bt.pairing || p != selection()) return;
    if (event == 15 && n == 12 && q[7] <= 1 && (q[7] || u32(q + 8) <= 999999)) {
        bt.prompt = CONFIRM;
        if (q[7]) note("Allow pairing without a comparison code?", false);
        else snprintf(bt.message, sizeof(bt.message), "Does the other device show %06u?", u32(q + 8));
    } else if (event == 23 && n == 12 && u32(q + 7) <= 999999) {
        snprintf(bt.message, sizeof(bt.message), "Enter %06u on the other device.", u32(q + 7));
    } else if ((event == 14 && n == 8) || (event == 16 && n == 7)) {
        bt.prompt = event == 14 ? PIN : PASSKEY;
        bt.min_digits = event == 16 ? 6 : q[7] ? 16 : 1;
        memset(bt.digits, 0, sizeof(bt.digits));
        note(event == 16 ? "Type the six-digit passkey." : "Type the device PIN.", false);
    }
}
static void leave(void) {
    if (fd < 0) return;
    struct peer* p = selection();
    if (bt.pairing && p && bt.pending != CANCEL) send_command(CANCEL, p->id, 7);
    close(fd);
    fd = -1;
    reset_page();
}
static void open_page(void) {
    if (fd >= 0) close(fd);
    reset_page();
    struct { uint16_t family, dev, channel; } address = {31, NO_INDEX, 3};
    fd = socket(31, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, 1);
    if (fd < 0 || bind(fd, (struct sockaddr*)&address, sizeof(address))) {
        if (fd >= 0) close(fd);
        fd = -1;
        note("Bluetooth management is unavailable.", true);
        return;
    }
    send_command(INDEX_LIST, NULL, 0);
}
static bool poll_events(uint64_t ms) {
    now = ms;
    if (fd < 0) return false;
    bool changed = false;
    for (int i = 0; i < 32; i++) {
        uint8_t buf[1100];
        int n = (int)read(fd, buf, sizeof(buf));
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
        if (n <= 0) {
            close(fd); fd = -1; reset_page();
            note("Lost the Bluetooth control connection.", true);
            return true;
        }
        receive_event(buf, (unsigned)n);
        changed = true;
    }
    if (bt.pending && now >= bt.deadline) {
        close(fd); fd = -1;
        reset_page();
        failure(8);
        return true;
    }
    return push_tick() || changed;
}
static void answer(void) {
    struct peer* p = selection();
    if (!p || !bt.pairing || !bt.prompt || bt.pending != PAIR) return;
    uint8_t data[24] = {0};
    memcpy(data, p->id, 7);
    unsigned n = 7;
    if (bt.prompt != CONFIRM) {
        unsigned length = (unsigned)strlen(bt.digits);
        if (length < bt.min_digits) return;
        if (bt.prompt == PASSKEY) {
            unsigned value = 0;
            for (unsigned i = 0; i < length; i++) value = value * 10 + (bt.digits[i] - '0');
            for (unsigned i = 0; i < 4; i++) data[7 + i] = (uint8_t)(value >> (8 * i));
            n = 11;
        } else { data[7] = (uint8_t)length; memcpy(data + 8, bt.digits, length); n = 24; }
    }
    if (send_command(bt.prompt, data, n)) {
        memset(bt.digits, 0, sizeof(bt.digits));
        bt.prompt = 0;
        note("Waiting for the other device...", false);
    }
}
enum { RETRY = 1, TOGGLE, SEARCH, LINK, ERASE, SEND, ABORT, FILES, FILE_SEND, FILE_CANCEL, PEER, FILE_ROW };
static void activate(int action) {
    struct peer* p = selection();
    if (push.stage) {
        if (action == FILE_CANCEL && push.stage != PUSH_CLOSE) push_end("Transfer cancelled.", false);
        else if (action == FILE_SEND) push_start();
        return;
    }
    uint8_t q[8] = {0};
    if (p) memcpy(q, p->id, 7);
    if (bt.pairing) {
        if (action == SEND) answer();
        if (action == ABORT && p && bt.pending != CANCEL && send_command(CANCEL, q, 7)) {
            memset(bt.digits, 0, sizeof(bt.digits));
            bt.prompt = 0;
            note("Cancelling pairing...", false);
        }
        return;
    }
    if (bt.pending) return;
    note("", false);
    switch (action) {
    case RETRY: open_page(); break;
    case FILES:
        if (p && !p->id[6] && (p->connected || p->paired)) push_pick(bt.local, p->id);
        break;
    case TOGGLE:
        if (bt.settings & POWERED) set_option(POWER, false);
        else { bt.enabling = true; enable_next(); }
        break;
    case SEARCH:
        if (bt.scan) { q[0] = (uint8_t)bt.scan; send_command(STOP, q, 1); break; }
        q[0] = (bt.settings & CLASSIC ? 1 : 0) | (bt.settings & HAS_LE ? 6 : 0);
        if (send_command(SCAN, q, 1)) {
            int keep = 0;
            for (int i = 0; i < bt.count; i++) if (bt.peers[i].connected || bt.peers[i].paired) bt.peers[keep++] = bt.peers[i];
            bt.count = keep; bt.selected = -1;
        }
        break;
    case LINK:
        if (!p || bt.scan) break;
        if (p->connected) send_command(DISCONNECT, q, 7);
        else if (!p->unavailable) {
            q[7] = 4; /* KeyboardDisplay */
            if (send_command(PAIR, q, 8)) note("Pairing with the selected device...", false);
        }
        break;
    case ERASE: if (p) { q[7] = 1; send_command(FORGET, q, 8); } break;
    }
}
/* The page. Every control's id is UI_ID(action, row). */
static void address_text(const uint8_t* a, char* out, size_t size) { snprintf(out, size, "%02X:%02X:%02X:%02X:%02X:%02X", a[5], a[4], a[3], a[2], a[1], a[0]); }
static int draw_files(int x, int y, int w) {   /* a file from Downloads to the chosen device */
    char line[144], address[20]; address_text(push.remote, address, sizeof(address)); struct peer* p = selection(); bool picking = push.stage == PUSH_PICK;
    ui_card(x, y, w, 76); set_badge(x + 16, y + 18, 40, G_UPLOAD, 0x0A84FF); snprintf(line, sizeof(line), "Send a file to %s", p && p->name[0] ? p->name : address); ui_txt_fit(x + 70, y + 28, w - 90, line, 15, 1, UI_TEXT); ui_txt_fit(x + 70, y + 49, w - 90, bt.message[0] ? bt.message : "Choose a file from Downloads", 12, 0, bt.error ? UI_ORANGE : UI_SUB); y += 76;
    if (picking) {
        y = set_head(x, y + SET_GAP, w, "Downloads", NULL); ui_card(x, y, w, push.count ? push.count * 40 + 8 : 70); if (!push.count) ui_txt_c(x + w / 2, y + 35, "There are no files in Downloads", 13, 0, UI_FAINT);
        for (int i = 0; i < push.count; i++) { int ry = y + 4 + i * 40; bool on = i == push.chosen; ui_row(UI_ID(FILE_ROW, i), x + 4, ry, w - 8, 40, on); ui_glyph(G_FILE, x + 16, ry + 11, 18, on ? 0xFFFFFF : UI_SUB); snprintf(line, sizeof(line), push.files[i].length < 1048576 ? "%.0f KB" : "%.1f MB", push.files[i].length < 1048576 ? push.files[i].length / 1024.0 + 0.5 : push.files[i].length / 1048576.0); int sw = ui_txt_w(line, 12, 0); ui_txt_fit(x + 46, ry + 20, w - 80 - sw, push.files[i].name, 13, 0, on ? 0xFFFFFF : UI_TEXT); ui_txt_r(x + w - 18, ry + 20, line, 12, 0, on ? 0xFFFFFF : UI_SUB); }
        y += push.count ? push.count * 40 + 8 : 70;
    } else if (push.source >= 0 && push.chosen >= 0 && push.files[push.chosen].length) { y += 14; ui_progress(x, y, w, 6, (int)((uint64_t)push.sent * 1000 / push.files[push.chosen].length), ui_accent); y += 6; }
    y += 16; int right = x + w; if (picking) { ui_button(UI_ID(FILE_SEND, 0), right - 110, y, 110, 34, "Send", 0, UI_PRIMARY | (push.chosen < 0 ? UI_OFF : 0)); right -= 120; }
    if (push.stage != PUSH_CLOSE) ui_button(UI_ID(FILE_CANCEL, 0), right - 100, y, 100, 34, "Cancel", 0, 0);
    return y + 34;
}
static int draw(int x, int y, int w) {
    if (push.stage) return draw_files(x, y, w);
    if (!bt.ready) {
        ui_empty(x + w / 2, y + 140, G_BLUETOOTH, bt.pending ? "Looking for an adapter" : "No Bluetooth", bt.pending ? "One moment" : bt.message[0] ? bt.message : "No Bluetooth adapter was found."); int bw = ui_button_w("Look again", G_REFRESH);
        if (!bt.pending) ui_button(UI_ID(RETRY, 0), x + (w - bw) / 2, y + 216, bw, 34, "Look again", G_REFRESH, 0);
        return y + 260;
    }
    char line[128]; bool on = (bt.settings & POWERED) != 0, idle = !bt.pending, joining = bt.pairing && bt.pending != CANCEL; const char* state = bt.pending && !bt.pairing && !bt.scan ? "One moment..." : !on ? "Off" : bt.scan ? "Looking for devices..." : bt.message[0] ? bt.message : "On";
    ui_card(x, y, w, 76); set_badge(x + 16, y + 18, 40, G_BLUETOOTH, on ? 0x0A84FF : 0x64697A); ui_txt_fit(x + 70, y + 28, w - 260, "Bluetooth", 15, 1, UI_TEXT); ui_txt_fit(x + 70, y + 49, w - 86 - (on ? 150 : 60), state, 12, 0, bt.error ? UI_ORANGE : UI_SUB);
    ui_switch(UI_ID(TOGGLE, 0), x + w - 54, y + 27, on, idle && !bt.scan ? 0 : UI_OFF); if (on) { int bw = ui_button_w(bt.scan ? "Stop" : "Search", 0); ui_button(UI_ID(SEARCH, 0), x + w - 70 - bw, y + 22, bw, 32, bt.scan ? "Stop" : "Search", 0, idle ? 0 : UI_OFF); } y += 76;
    if (!on) return set_note(x, y + 14, w, G_INFO, UI_FAINT, "Turn Bluetooth on to pair a phone, a keyboard or a headset and to send files.");
    y = set_head(x, y + SET_GAP, w, "Devices", NULL); int extra = bt.selected >= 0 && bt.selected < bt.count ? joining && bt.prompt ? 88 : 48 : 0; ui_card(x, y, w, bt.count ? bt.count * SET_ROW + extra : 80);
    if (!bt.count) { ui_txt_c(x + w / 2, y + 40, bt.scan ? "Put the device into pairing mode" : "Put the device into pairing mode, then choose Search", 13, 0, UI_FAINT); y += 80; }
    for (int i = 0; i < bt.count; i++) {
        struct peer* p = &bt.peers[i]; int id = UI_ID(PEER, i); char address[20]; address_text(p->id, address, sizeof(address)); ui_hot(id, x, y, w, SET_ROW); if (i == bt.selected) ui_tint(x + 4, y + 4, w - 8, SET_ROW + extra - 8, 9, 0xFFFFFF, 14); else if (ui_over(id)) ui_tint(x + 4, y + 4, w - 8, SET_ROW - 8, 9, 0xFFFFFF, 10);
        if (i && i != bt.selected && i - 1 != bt.selected) set_line(x + 32, y, w - 32);
        snprintf(line, sizeof(line), "%s%s", address, p->id[6] ? ", low energy" : ""); const char* what = p->connected ? "Connected" : p->paired ? "Paired" : p->unavailable ? "Only announces itself" : p->rssi == 127 ? "" : p->rssi >= -60 ? "Near" : p->rssi >= -80 ? "In range" : "Far away";
        ui_glyph(G_BLUETOOTH, x + 16, y + 16, 18, p->connected ? UI_GREEN : UI_SUB); set_row(x + 34, y, w - 34, SET_ROW, p->name[0] ? p->name : "Unnamed device", line, ui_txt_w(what, 12, 0)); ui_txt_r(x + w - 16, y + 25, what, 12, 0, p->connected ? UI_GREEN : UI_SUB); ui_note_button(x, y, w, SET_ROW, p->name[0] ? p->name : address); y += SET_ROW;
        if (i != bt.selected) continue;
        int right = x + w - 16;
        if (joining) {
            if (bt.prompt) { ui_txt_fit(x + 50, y + 12, w - 70, bt.message, 13, 1, UI_TEXT); y += 40;
                ui_button(UI_ID(SEND, 0), right - 110, y, 110, 34, bt.prompt == CONFIRM ? "Yes, pair" : "Pair", 0, UI_PRIMARY | (bt.prompt != CONFIRM && strlen(bt.digits) < bt.min_digits ? UI_OFF : 0)); right -= 118;
                if (bt.prompt == PIN || bt.prompt == PASSKEY) { ui_box(x + 50, y + 1, 190, 32, 8, UI_FIELD); ui_stroke_color(x + 50, y + 1, 190, 32, 8, ui_accent, 255); ui_txt(x + 62, y + 17, bt.digits[0] ? bt.digits : "", 15, 1, UI_TEXT); } }
            else ui_txt_fit(x + 50, y + 17, w - 180, bt.message, 12, 0, UI_SUB);
            ui_button(UI_ID(ABORT, 0), right - 90, y, 90, 34, "Cancel", 0, 0); y += 48; continue;
        }
        int busy = idle && !bt.scan ? 0 : UI_OFF, bw;
        if (p->connected || !p->unavailable) { const char* label = p->connected ? "Disconnect" : p->paired ? "Connect" : "Pair"; bw = ui_button_w(label, 0); ui_button(UI_ID(LINK, 0), right - bw, y, bw, 34, label, 0, (p->connected ? 0 : UI_PRIMARY) | busy); right -= bw + 8; }
        if (p->paired) { bw = ui_button_w("Forget", 0); ui_button(UI_ID(ERASE, 0), right - bw, y, bw, 34, "Forget", 0, busy); right -= bw + 8; }
        if (!p->id[6] && (p->connected || p->paired)) { bw = ui_button_w("Send a file", 0); ui_button(UI_ID(FILES, 0), right - bw, y, bw, 34, "Send a file", 0, busy); }
        y += 48;
    }
    return set_note(x, y + 12, w, G_INFO, UI_FAINT, "A pairing lasts until NexusOS is shut down. Sound and game controllers over Bluetooth are not supported yet.");
}
static void click(int id, int x, int y) {
    (void)x; (void)y; int kind = UI_KIND(id), i = UI_INDEX(id);
    if (kind == FILE_ROW) { if (push.stage == PUSH_PICK && i < push.count) { push.chosen = i; note("Check the file and the device before sending.", false); } }
    else if (kind == PEER) { if (!bt.pending && !push.stage && i < bt.count) { bt.selected = bt.selected == i ? -1 : i; note("", false); } }
    else if (kind) activate(kind);
}
static void type_digit(char k) {
    if (bt.prompt != PIN && bt.prompt != PASSKEY) return;
    unsigned n = (unsigned)strlen(bt.digits); if (k >= '0' && k <= '9' && n < (bt.prompt == PIN ? 16U : 6U)) bt.digits[n] = k;
}
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    (void)mods; if (!bt.prompt || !bt.pairing) return false;
    unsigned n = (unsigned)strlen(bt.digits);
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) answer(); else if (sym == XKB_KEY_Escape) activate(ABORT); else if (sym == XKB_KEY_BackSpace) { if (n) bt.digits[n - 1] = 0; } else type_digit(utf8[0]);
    return true;
}
static void enter(void) { now = app_ms(); open_page(); }
static bool tick(void) { return poll_events(app_ms()); }
const struct settings_page settings_bluetooth = {"bluetooth", "Bluetooth", G_BLUETOOTH, 0x7AA5FF, "headset keyboard phone pair send file wireless", enter, leave, draw, NULL, click, NULL, key, tick};
