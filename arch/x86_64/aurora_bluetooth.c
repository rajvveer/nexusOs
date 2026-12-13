/* Aurora Network Bluetooth page. HCI management and outbound Bluetooth Classic Object Push.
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
#include "../../kernel/appui.h"

enum { INDEX_LIST = 3, INFO = 4, POWER = 5, SSP = 11, LE = 13,
       DISCONNECT = 20, CONNECTIONS = 21, PIN = 22, PAIR = 25, CANCEL = 26, FORGET = 27,
       CONFIRM = 28, PASSKEY = 30, SCAN = 35, STOP = 36, SECURE = 45 };
enum { POWERED = 1, HAS_SSP = 64, CLASSIC = 128, HAS_LE = 512, HAS_SC = 2048 };
enum { NO_INDEX = 65535, ROWS = 8, ROW_H = 43, MAX_PEERS = 64 };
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
    int count, selected, first;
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
        bt.scan = bt.count = bt.first = 0;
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
void aurora_bt_leave(void) {
    if (fd < 0) return;
    struct peer* p = selection();
    if (bt.pairing && p && bt.pending != CANCEL) send_command(CANCEL, p->id, 7);
    close(fd);
    fd = -1;
    reset_page();
}
void aurora_bt_open(uint64_t ms) {
    now = ms;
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
bool aurora_bt_tick(uint64_t ms) {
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
void aurora_bt_key(char k) {
    if (bt.prompt != PIN && bt.prompt != PASSKEY) return;
    unsigned n = (unsigned)strlen(bt.digits);
    if (k == '\n') answer();
    else if ((k == '\b' || k == 127) && n) bt.digits[n - 1] = 0;
    else if (k >= '0' && k <= '9' && n < (bt.prompt == PIN ? 16U : 6U)) bt.digits[n] = k;
}
/* Use the same geometry for rendering and hit tests, relative to the content. */
enum { RETRY, TOGGLE, SEARCH, PREVIOUS, NEXT, LINK, ERASE, SEND, ABORT, FILES, FILE_SEND, FILE_CANCEL };
struct button { int x, y, width, action; };
static struct button buttons[8];
static int button_count, rows_y;
static void button(int x, int y, int left, int top, int width, int action, const char* label, bool primary) {
    buttons[button_count++] = (struct button){left, top, width, action};
    appui_px_button(x + left, y + top, width, 30, label, primary);
}
static void push_draw(int x, int y, int w, int top) {
    const uint8_t* a = push.remote;
    char line[144];
    snprintf(line, sizeof(line), "Send to %02X:%02X:%02X:%02X:%02X:%02X", a[5],a[4],a[3],a[2],a[1],a[0]);
    appui_px_text(x + 18, y + top, line, APPUI_F_BOLD, APPUI_TEXT);
    appui_px_text(x + 18, y + top + 27, "Downloads", APPUI_F_SMALL, APPUI_SUBTLE);
    rows_y = top + 50;
    int actions = rows_y;
    if (push.stage == PUSH_PICK) {
        int end = push.count < push.first + ROWS ? push.count : push.first + ROWS;
        appui_px_card(x + 12, y + rows_y - 4, w - 24, ROW_H * (end - push.first) + 8, 10, APPUI_PANEL);
        for (int i = push.first; i < end; i++) {
            int ry = y + rows_y + ROW_H * (i - push.first);
            struct push_file* f = &push.files[i];
            if (i == push.chosen) appui_px_row(x + 16, ry, w - 32, ROW_H - 1, true);
            snprintf(line, sizeof(line), "%.32s%s", f->name, strlen(f->name) > 32 ? "..." : "");
            appui_px_text(x + 26, ry + 11, line, APPUI_F_BODY, APPUI_TEXT);
            snprintf(line, sizeof(line), "%u bytes", f->length);
            appui_px_text_r(x + w - 26, ry + 13, line, APPUI_F_SMALL, APPUI_SUBTLE);
        }
        actions += ROW_H * (end - push.first) + 17;
        if (push.first) button(x, y, 18, actions, 72, PREVIOUS, "Back", false);
        if (end < push.count) button(x, y, 98, actions, 72, NEXT, "More", false);
        if (push.chosen >= 0) button(x, y, w - 132, actions, 114, FILE_SEND, "Send file", true);
    }
    if (push.stage != PUSH_CLOSE) button(x, y, w - 242, actions, 100, FILE_CANCEL, "Cancel", false);
    appui_px_text(x + 18, y + actions + 47, bt.message, APPUI_F_BODY, APPUI_TEXT);
    if (push.chosen >= 0) {
        const char* file = push.files[push.chosen].name;
        for (int i = 0; *file; i++) {
            snprintf(line, sizeof(line), "%.32s", file);
            appui_px_text(x + 18, y + actions + 78 + i * 21, line, APPUI_F_BOLD, APPUI_TEXT);
            file += strlen(line);
        }
    }
}
void aurora_bt_draw(int x, int y, int w, int cy) {
    int top = cy - y, left = x + 18;
    button_count = 0;
    if (push.stage) { push_draw(x, y, w, top); return; }
    if (!bt.ready) {
        appui_px_text(left, cy + 7, bt.pending ? "Checking for Bluetooth adapters..." : bt.message,
                      APPUI_F_BODY, bt.error ? APPUI_ORANGE : APPUI_SUBTLE);
        if (!bt.pending) button(x, y, w - 120, top, 100, RETRY, "Refresh", false);
        return;
    }
    char line[128];
    bool on = (bt.settings & POWERED) != 0;
    snprintf(line, sizeof(line), "Bluetooth   /   hci%u   /   %s", bt.index, !on ? "Off" : bt.scan ? "Scanning..." : "On");
    appui_px_text(left, cy + 7, line, APPUI_F_BODY, on ? APPUI_GREEN : APPUI_TEXT);
    if (!bt.pending) {
        if (!bt.scan) button(x, y, w - 120, top, 100, TOGGLE, on ? "Turn off" : "Turn on", !on);
        if (on) button(x, y, w - 230, top, 100, SEARCH, bt.scan ? "Stop" : "Scan", !bt.scan);
    }
    rows_y = top + 48;
    int end = bt.count < bt.first + ROWS ? bt.count : bt.first + ROWS;
    if (on) {
        appui_px_card(left - 6, y + rows_y - 4, w - 24, ROW_H * (end > bt.first ? end - bt.first : 1) + 8, 10, APPUI_PANEL);
        if (!bt.count) appui_px_text(left + 8, y + rows_y + 12, bt.scan ? "Looking for nearby devices..." :
            "Put the device in pairing mode, then choose Scan.", APPUI_F_BODY, APPUI_SUBTLE);
        for (int i = bt.first; i < end; i++) {
            int row = y + rows_y + ROW_H * (i - bt.first);
            struct peer* p = &bt.peers[i];
            const uint8_t* a = p->id;
            if (i == bt.selected) appui_px_row(left - 2, row, w - 32, ROW_H - 1, true);
            appui_px_text(left + 8, row + 3, p->name[0] ? p->name : "Unnamed device", APPUI_F_BODY, APPUI_TEXT);
            snprintf(line, sizeof(line), "%02X:%02X:%02X:%02X:%02X:%02X    %s", a[5], a[4], a[3], a[2], a[1], a[0],
                     a[6] == 0 ? "Classic" : a[6] == 1 ? "LE public" : "LE random");
            appui_px_text(left + 8, row + 23, line, APPUI_F_SMALL, APPUI_SUBTLE);
            if (p->rssi != 127) snprintf(line, sizeof(line), "%d dBm", p->rssi);
            else line[0] = 0;
            appui_px_text_r(x + w - 26, row + 14, p->connected ? "Connected" : p->paired ? "Paired" :
                            p->unavailable ? "Broadcast only" : line, APPUI_F_SMALL, p->connected ? APPUI_GREEN : APPUI_SUBTLE);
        }
    }
    int actions = rows_y + (on ? ROW_H * (end > bt.first ? end - bt.first : 1) + 17 : 0);
    struct peer* p = selection();
    if (bt.pairing && bt.pending != CANCEL) {
        button(x, y, w - 239, actions, 100, ABORT, "Cancel", false);
        if (bt.prompt) button(x, y, w - 129, actions, 110, SEND, bt.prompt == CONFIRM ? "Confirm" : "Submit", true);
        if (bt.prompt == PIN || bt.prompt == PASSKEY) {
            char mask[17] = {0};
            memset(mask, '*', strlen(bt.digits));
            appui_px_secret_field(left, y + actions, 165, 30, mask, true);
        }
    } else if (!bt.pending && on) {
        if (bt.first) button(x, y, 18, actions, 72, PREVIOUS, "Back", false);
        if (end < bt.count) button(x, y, 98, actions, 72, NEXT, "More", false);
        if (p && !bt.scan) {
            if (!p->id[6] && (p->connected || p->paired))
                button(x, y, w - 353, actions, 98, FILES, "Send file", false);
            button(x, y, w - 245, actions, 92, ERASE, "Forget", false);
            if (p->connected || !p->unavailable)
                button(x, y, w - 143, actions, 125, LINK, p->connected ? "Disconnect" : "Pair & link", true);
        }
    }
    appui_px_text(left, y + actions + 44, bt.pending && !bt.pairing ? "Waiting for the adapter..." : bt.message,
                  APPUI_F_BODY, bt.error ? APPUI_ORANGE : APPUI_TEXT);
    appui_px_text(left, y + actions + 71, "Pairing is for this session. Audio and input profiles are separate.", APPUI_F_SMALL, APPUI_SUBTLE);
}
static void activate(int action) {
    struct peer* p = selection();
    if (push.stage) {
        if (action == FILE_CANCEL && push.stage != PUSH_CLOSE) push_end("Transfer cancelled.", false);
        else if (action == FILE_SEND) push_start();
        else if (push.stage == PUSH_PICK) {
            if (action == NEXT && push.first + ROWS < push.count) push.first += ROWS;
            if (action == PREVIOUS && push.first >= ROWS) push.first -= ROWS;
            push.chosen = -1;
        }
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
    case RETRY: aurora_bt_open(now); break;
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
            bt.count = keep; bt.selected = -1; bt.first = 0;
        }
        break;
    case PREVIOUS: if (bt.first >= ROWS) bt.first -= ROWS; bt.selected = -1; break;
    case NEXT: if (bt.first + ROWS < bt.count) bt.first += ROWS; bt.selected = -1; break;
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
void aurora_bt_click(int x, int y) {
    for (int i = 0; i < button_count; i++) {
        struct button* b = &buttons[i];
        if (x >= b->x && x < b->x + b->width && y >= b->y && y < b->y + 30) { activate(b->action); return; }
    }
    if (push.stage) {
        if (push.stage == PUSH_PICK && x >= 16 && y >= rows_y && y < rows_y + ROW_H * ROWS) {
            int at = push.first + (y - rows_y) / ROW_H;
            if (at < push.count) {
                push.chosen = at;
                note("Verify the filename and device address before sending.", false);
            }
        }
        return;
    }
    if (!bt.pending && y >= rows_y && y < rows_y + ROW_H * ROWS) {
        int at = bt.first + (y - rows_y) / ROW_H;
        if (at < bt.count) { bt.selected = at; note("", false); }
    }
}
