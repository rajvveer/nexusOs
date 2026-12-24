/* RemoteDesktop test client (tests/test_aurora_remotedesktop2.py, desk3b): xdg-desktop-portal's RemoteDesktop through
 * Aurora's backend. Output lines start with "ET ".
 *   eis-test notify   devices keyboard|pointer|touchscreen + ScreenCast.SelectSources (windows): the picker's first
 *                     window (touch-test). On that window stream: NotifyPointerMotionAbsolute + a click at (120,90),
 *                     NotifyTouchDown/Up at (200,150); then Notes on /home/nexus/rd2.txt typed with keysyms through
 *                     the active (German) layout - "zy@" + EuroSign + udiaeresis - and saved with Ctrl+S.
 *   eis-test eis      an input-only session (no screen: Aurora's remote indicator shows it), ConnectToEIS, libei
 *                     (libei.so.1, dlopen'ed) binds pointer, absolute pointer, keyboard and touch: the dock's Calculator
 *                     clicked by absolute position, its title bar dragged by relative motion (+300,+150), a scroll step,
 *                     Notes on /home/nexus/eis.txt typed "eis" by key codes + Ctrl+S, a touch on the touch-test window;
 *                     then it waits (the test stops the session from the menu bar) and reports the disconnect. */
#define _GNU_SOURCE
#include <dbus/dbus.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <libei.h>

#define DEST "org.freedesktop.portal.Desktop"
#define OBJ "/org/freedesktop/portal/desktop"
static DBusConnection* bus;
static void out(const char* format, ...) { va_list l; va_start(l, format); printf("ET "); vprintf(format, l); printf("\n"); fflush(stdout); va_end(l); }
static uint64_t ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }

/* ---- portal plumbing (as portal_test_user.c) ---- */
static char want_request[300]; static bool responded; static dbus_uint32_t response_code, response_devices, response_node; static int response_streams;
static void parse_results(DBusMessageIter* dict) {
    response_devices = 0; response_node = 0; response_streams = 0;
    for (; dbus_message_iter_get_arg_type(dict) == DBUS_TYPE_DICT_ENTRY; dbus_message_iter_next(dict)) {
        DBusMessageIter e, v; dbus_message_iter_recurse(dict, &e); const char* key; dbus_message_iter_get_basic(&e, &key); dbus_message_iter_next(&e); dbus_message_iter_recurse(&e, &v);
        if (!strcmp(key, "devices") && dbus_message_iter_get_arg_type(&v) == DBUS_TYPE_UINT32) dbus_message_iter_get_basic(&v, &response_devices);
        if (!strcmp(key, "streams") && dbus_message_iter_get_arg_type(&v) == DBUS_TYPE_ARRAY) {
            DBusMessageIter a; dbus_message_iter_recurse(&v, &a);
            for (; dbus_message_iter_get_arg_type(&a) == DBUS_TYPE_STRUCT; dbus_message_iter_next(&a)) { DBusMessageIter st; dbus_message_iter_recurse(&a, &st); if (!response_streams) dbus_message_iter_get_basic(&st, &response_node); response_streams++; }
        }
    }
}
static DBusHandlerResult filter(DBusConnection* c, DBusMessage* m, void* d) {
    (void)c; (void)d;
    if (dbus_message_is_signal(m, "org.freedesktop.portal.Request", "Response") && !strcmp(dbus_message_get_path(m), want_request)) {
        DBusMessageIter it, dict; dbus_message_iter_init(m, &it); dbus_message_iter_get_basic(&it, &response_code); dbus_message_iter_next(&it);
        if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY) { dbus_message_iter_recurse(&it, &dict); parse_results(&dict); }
        responded = true;
    }
    if (dbus_message_is_signal(m, "org.freedesktop.portal.Session", "Closed")) out("SESSION CLOSED %s", dbus_message_get_path(m));
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}
static const char* token(void) { static char t[40]; static int n; snprintf(t, sizeof(t), "et%ld_%d", (long)getpid(), ++n); return t; }
static void expect_request(const char* tok) {
    char sender[128]; snprintf(sender, sizeof(sender), "%s", dbus_bus_get_unique_name(bus) + 1); for (char* p = sender; *p; p++) if (*p == '.') *p = '_';
    snprintf(want_request, sizeof(want_request), "/org/freedesktop/portal/desktop/request/%s/%s", sender, tok); responded = false;
    char rule[512]; snprintf(rule, sizeof(rule), "type='signal',interface='org.freedesktop.portal.Request',path='%s'", want_request); dbus_bus_add_match(bus, rule, NULL);
}
static void wait_response(int seconds) { uint64_t end = ms() + (uint64_t)seconds * 1000; while (!responded && ms() < end) dbus_connection_read_write_dispatch(bus, 200); }
static DBusMessage* call(DBusMessage* m, char* error, size_t size) {
    DBusError e; dbus_error_init(&e); DBusMessage* r = dbus_connection_send_with_reply_and_block(bus, m, 60000, &e); dbus_message_unref(m);
    if (!r) { snprintf(error, size, "%s: %s", e.name, e.message); dbus_error_free(&e); } return r;
}
static void dict_s(DBusMessageIter* d, const char* key, const char* value) { DBusMessageIter e, v; dbus_message_iter_open_container(d, DBUS_TYPE_DICT_ENTRY, NULL, &e); dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&e, DBUS_TYPE_VARIANT, "s", &v); dbus_message_iter_append_basic(&v, DBUS_TYPE_STRING, &value); dbus_message_iter_close_container(&e, &v); dbus_message_iter_close_container(d, &e); }
static void dict_u(DBusMessageIter* d, const char* key, dbus_uint32_t value) { DBusMessageIter e, v; dbus_message_iter_open_container(d, DBUS_TYPE_DICT_ENTRY, NULL, &e); dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&e, DBUS_TYPE_VARIANT, "u", &v); dbus_message_iter_append_basic(&v, DBUS_TYPE_UINT32, &value); dbus_message_iter_close_container(&e, &v); dbus_message_iter_close_container(d, &e); }
static bool session(bool screen, char* path, size_t size) {   /* CreateSession, SelectDevices(7), [SelectSources windows], Start */
    char error[600], sender[128], stok[40]; static int n; snprintf(stok, sizeof(stok), "es%ld_%d", (long)getpid(), ++n);
    snprintf(sender, sizeof(sender), "%s", dbus_bus_get_unique_name(bus) + 1); for (char* p = sender; *p; p++) if (*p == '.') *p = '_';
    snprintf(path, size, "/org/freedesktop/portal/desktop/session/%s/%s", sender, stok);
    static const char* const ifaces[] = {"org.freedesktop.portal.RemoteDesktop", "org.freedesktop.portal.RemoteDesktop", "org.freedesktop.portal.ScreenCast", "org.freedesktop.portal.RemoteDesktop"};
    static const char* const methods[] = {"CreateSession", "SelectDevices", "SelectSources", "Start"};
    for (int step = 0; step < 4; step++) {
        if (step == 2 && !screen) continue;
        const char* tok = token(); expect_request(tok); DBusMessageIter it, dict; const char* sp = path; const char* parent = "";
        DBusMessage* m = dbus_message_new_method_call(DEST, OBJ, ifaces[step], methods[step]); dbus_message_iter_init_append(m, &it);
        if (step) dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &sp);
        if (step == 3) dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &parent);
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict); dict_s(&dict, "handle_token", tok);
        if (step == 0) dict_s(&dict, "session_handle_token", stok);
        if (step == 1) dict_u(&dict, "types", 7);
        if (step == 2) dict_u(&dict, "types", 2);
        dbus_message_iter_close_container(&it, &dict);
        DBusMessage* r = call(m, error, sizeof(error)); if (!r) { out("%s ERROR %s", methods[step], error); return false; } dbus_message_unref(r);
        wait_response(step == 3 ? 120 : 20);
        if (!responded || response_code) { out("%s response=%u", methods[step], responded ? response_code : 99); return false; }
    }
    char rule[512]; snprintf(rule, sizeof(rule), "type='signal',interface='org.freedesktop.portal.Session',path='%s'", path); dbus_bus_add_match(bus, rule, NULL);
    return true;
}
static bool rd(const char* session_path, const char* member, const char* types, ...) {   /* u i d */
    char error[600]; DBusMessageIter it, dict; va_list l; va_start(l, types);
    DBusMessage* m = dbus_message_new_method_call(DEST, OBJ, "org.freedesktop.portal.RemoteDesktop", member);
    dbus_message_iter_init_append(m, &it); dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &session_path);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict); dbus_message_iter_close_container(&it, &dict);
    for (const char* t = types; *t; t++) {
        if (*t == 'u') { dbus_uint32_t v = va_arg(l, unsigned); dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &v); }
        else if (*t == 'i') { dbus_int32_t v = va_arg(l, int); dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &v); }
        else { double v = va_arg(l, double); dbus_message_iter_append_basic(&it, DBUS_TYPE_DOUBLE, &v); }
    }
    va_end(l);
    DBusMessage* r = call(m, error, sizeof(error)); if (!r) { out("%s ERROR %s", member, error); return false; }
    dbus_message_unref(r); return true;
}
static void close_session(const char* path) { char error[600]; DBusMessage* r = call(dbus_message_new_method_call(DEST, path, "org.freedesktop.portal.Session", "Close"), error, sizeof(error)); if (r) dbus_message_unref(r); }
static void sym(const char* s, int keysym) { rd(s, "NotifyKeyboardKeysym", "iu", keysym, 1u); usleep(40000); rd(s, "NotifyKeyboardKeysym", "iu", keysym, 0u); usleep(40000); }
static void key(const char* s, int code) { rd(s, "NotifyKeyboardKeycode", "iu", code, 1u); usleep(40000); rd(s, "NotifyKeyboardKeycode", "iu", code, 0u); usleep(40000); }
static pid_t notes(const char* file) {   /* Notes on an empty file */
    int fd = open(file, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); if (fd >= 0) close(fd);
    pid_t pid = fork(); if (!pid) { execl("/bin/aurora-app", "aurora-app", "notes", file, (char*)NULL); _exit(127); }
    sleep(7); return pid;
}
static bool window_rect(const char* app, int* x, int* y) {   /* Aurora's control socket: capture-windows */
    const char* run = getenv("XDG_RUNTIME_DIR"); if (!run) run = "/run/user/1000";
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); if (s < 0) return false;
    struct sockaddr_un a = {.sun_family = AF_UNIX}; snprintf(a.sun_path, sizeof(a.sun_path), "%s/aurora-control", run);
    static char buf[32768]; size_t used = 0; bool found = false;
    if (!connect(s, (struct sockaddr*)&a, sizeof(a)) && write(s, "capture-windows\n", 16) == 16) {
        ssize_t r; while (used < sizeof(buf) - 1 && (r = read(s, buf + used, sizeof(buf) - 1 - used)) > 0) { used += (size_t)r; buf[used] = 0; if (strstr(buf, "\nOK") || strstr(buf, "ERROR")) break; }
    }
    close(s); buf[used] = 0;
    for (char* save = NULL, *line = strtok_r(buf, "\n", &save); line && !found; line = strtok_r(NULL, "\n", &save)) {
        char id[64], who[96]; int w, h, mini, ws;
        if (sscanf(line, "window id=%63s x=%d y=%d w=%d h=%d minimized=%d workspace=%d app=%95s", id, x, y, &w, &h, &mini, &ws, who) == 8 && !strcmp(who, app)) found = true;
    }
    return found;
}

static int notify(void) {
    char s[300]; enum { BTN_LEFT_ = 272, KEY_LEFTCTRL_ = 29, KEY_S_ = 31 };
    bool ok = session(true, s, sizeof(s));
    out("NOTIFY STARTED ok=%d devices=%u streams=%d node=%u", ok, response_devices, response_streams, response_node);
    if (!ok) return 1;
    dbus_uint32_t node = response_node;
    bool pointed = rd(s, "NotifyPointerMotionAbsolute", "udd", node, 120.0, 90.0); usleep(300000);
    rd(s, "NotifyPointerButton", "iu", BTN_LEFT_, 1u); usleep(100000); rd(s, "NotifyPointerButton", "iu", BTN_LEFT_, 0u); usleep(500000);
    out("NOTIFY WINDOW POINTER ok=%d", pointed);
    bool touched = rd(s, "NotifyTouchDown", "uudd", node, 0u, 200.0, 150.0); usleep(200000); bool up = rd(s, "NotifyTouchUp", "u", 0u); usleep(500000);
    out("NOTIFY TOUCH ok=%d up=%d", touched, up);
    bool refused = !rd(s, "NotifyTouchUp", "u", 0u) && !rd(s, "NotifyTouchDown", "uudd", node, 12u, 1.0, 1.0);   /* not down / slot out of range */
    out("NOTIFY TOUCH HOSTILE %s", refused ? "PASS refused" : "FAIL accepted");
    pid_t editor = notes("/home/nexus/rd2.txt");
    sym(s, 'z'); sym(s, 'y'); sym(s, '@'); sym(s, 0x20ac); sym(s, 0xfc);   /* German: z/y swapped, @ = AltGr+Q, euro = AltGr+E, u-umlaut on its own key */
    usleep(300000); rd(s, "NotifyKeyboardKeycode", "iu", KEY_LEFTCTRL_, 1u); key(s, KEY_S_); rd(s, "NotifyKeyboardKeycode", "iu", KEY_LEFTCTRL_, 0u);
    out("NOTIFY TYPED"); sleep(2);
    if (editor > 0) { kill(editor, SIGTERM); waitpid(editor, NULL, 0); }   /* out of the way of the EIS touch on touch-test */
    close_session(s); sleep(1); out("NOTIFY DONE"); return 0;
}

/* ---- libei, loaded at run time ---- */
#define EI_FUNCS(X) X(ei_new_sender) X(ei_configure_name) X(ei_setup_backend_fd) X(ei_get_fd) X(ei_dispatch) X(ei_get_event) X(ei_event_unref) \
    X(ei_event_get_type) X(ei_event_get_seat) X(ei_event_get_device) X(ei_seat_bind_capabilities) X(ei_device_ref) X(ei_device_has_capability) \
    X(ei_device_get_name) X(ei_device_start_emulating) X(ei_device_frame) X(ei_now) X(ei_device_pointer_motion) X(ei_device_pointer_motion_absolute) \
    X(ei_device_button_button) X(ei_device_scroll_discrete) X(ei_device_keyboard_key) X(ei_device_touch_new) X(ei_touch_down) X(ei_touch_motion) \
    X(ei_touch_up) X(ei_touch_unref) X(ei_device_keyboard_get_keymap) X(ei_keymap_get_type) X(ei_keymap_get_size) X(ei_device_get_region) \
    X(ei_region_get_x) X(ei_region_get_y) X(ei_region_get_width) X(ei_region_get_height) X(ei_unref)
#define EI_DECLARE(name) static __typeof__(name)* f_##name;
EI_FUNCS(EI_DECLARE)
static struct ei* ei; static struct ei_device *d_rel, *d_abs, *d_kbd, *d_touch; static uint32_t sequence; static bool disconnected;
static void ei_pump(int timeout_ms) {
    uint64_t end = ms() + (uint64_t)timeout_ms;
    do {
        struct pollfd p = {f_ei_get_fd(ei), POLLIN, 0}; int left = (int)(end - ms()); if (left < 0) left = 0;
        poll(&p, 1, left > 50 ? 50 : left); f_ei_dispatch(ei);
        struct ei_event* e;
        while ((e = f_ei_get_event(ei))) {
            enum ei_event_type t = f_ei_event_get_type(e);
            if (t == EI_EVENT_CONNECT) out("EIS CONNECTED");
            else if (t == EI_EVENT_DISCONNECT) { out("EIS DISCONNECTED"); disconnected = true; }
            else if (t == EI_EVENT_SEAT_ADDED) f_ei_seat_bind_capabilities(f_ei_event_get_seat(e), EI_DEVICE_CAP_POINTER, EI_DEVICE_CAP_POINTER_ABSOLUTE, EI_DEVICE_CAP_KEYBOARD,
                                                                        EI_DEVICE_CAP_TOUCH, EI_DEVICE_CAP_BUTTON, EI_DEVICE_CAP_SCROLL, NULL);
            else if (t == EI_EVENT_DEVICE_ADDED) {
                struct ei_device* d = f_ei_event_get_device(e); const char* name = f_ei_device_get_name(d);
                if (f_ei_device_has_capability(d, EI_DEVICE_CAP_KEYBOARD) && !d_kbd) { d_kbd = f_ei_device_ref(d); struct ei_keymap* k = f_ei_device_keyboard_get_keymap(d);
                    out("EIS DEVICE keyboard \"%s\" keymap=%s size=%zu", name, k && f_ei_keymap_get_type(k) == EI_KEYMAP_TYPE_XKB ? "xkb" : "none", k ? f_ei_keymap_get_size(k) : (size_t)0); }
                else if (f_ei_device_has_capability(d, EI_DEVICE_CAP_POINTER_ABSOLUTE) && !d_abs) { d_abs = f_ei_device_ref(d); struct ei_region* r = f_ei_device_get_region(d, 0);
                    out("EIS DEVICE absolute \"%s\" region=%ux%u+%u+%u", name, r ? f_ei_region_get_width(r) : 0, r ? f_ei_region_get_height(r) : 0, r ? f_ei_region_get_x(r) : 0, r ? f_ei_region_get_y(r) : 0); }
                else if (f_ei_device_has_capability(d, EI_DEVICE_CAP_TOUCH) && !d_touch) { d_touch = f_ei_device_ref(d); out("EIS DEVICE touch \"%s\"", name); }
                else if (f_ei_device_has_capability(d, EI_DEVICE_CAP_POINTER) && !d_rel) { d_rel = f_ei_device_ref(d); out("EIS DEVICE pointer \"%s\"", name); }
            } else if (t == EI_EVENT_DEVICE_RESUMED) f_ei_device_start_emulating(f_ei_event_get_device(e), ++sequence);
            f_ei_event_unref(e);
        }
    } while (ms() < end);
}
static void frame(struct ei_device* d) { f_ei_device_frame(d, f_ei_now(ei)); ei_pump(20); }
static int eis(void) {
    void* lib = dlopen("libei.so.1", RTLD_NOW | RTLD_LOCAL); if (!lib) { out("EIS ERROR libei.so.1: %s", dlerror()); return 1; }
#define EI_LOAD(name) if (!(f_##name = (__typeof__(name)*)dlsym(lib, #name))) { out("EIS ERROR libei lacks %s", #name); return 1; }
    EI_FUNCS(EI_LOAD)
    char s[300]; enum { BTN_LEFT_ = 272, KEY_LEFTCTRL_ = 29, KEY_S_ = 31, KEY_E_ = 18, KEY_I_ = 23 };
    bool ok = session(false, s, sizeof(s));
    out("EIS STARTED ok=%d devices=%u streams=%d", ok, response_devices, response_streams);
    if (!ok) return 1;
    char error[600]; DBusMessageIter it, dict; const char* sp = s;
    DBusMessage* m = dbus_message_new_method_call(DEST, OBJ, "org.freedesktop.portal.RemoteDesktop", "ConnectToEIS");
    dbus_message_iter_init_append(m, &it); dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &sp);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict); dbus_message_iter_close_container(&it, &dict);
    DBusMessage* r = call(m, error, sizeof(error)); int fd = -1;
    if (!r || !dbus_message_get_args(r, NULL, DBUS_TYPE_UNIX_FD, &fd, DBUS_TYPE_INVALID)) { out("EIS ConnectToEIS ERROR %s", r ? "no fd" : error); if (r) dbus_message_unref(r); return 1; }
    dbus_message_unref(r); out("EIS FD ok");
    bool notify_refused = !rd(s, "NotifyKeyboardKeycode", "iu", 30, 1u);   /* the session sends through EIS now */
    out("EIS NOTIFY-AFTER-EIS %s", notify_refused ? "PASS refused" : "FAIL accepted");
    ei = f_ei_new_sender(NULL); f_ei_configure_name(ei, "eis-test");
    if (f_ei_setup_backend_fd(ei, fd)) { out("EIS ERROR setup"); return 1; }
    for (int i = 0; i < 50 && (!d_rel || !d_abs || !d_kbd || !d_touch); i++) ei_pump(100);
    out("EIS READY pointer=%d absolute=%d keyboard=%d touch=%d", d_rel != NULL, d_abs != NULL, d_kbd != NULL, d_touch != NULL);
    if (!d_rel || !d_abs || !d_kbd || !d_touch) return 1;
    ei_pump(500);
    int wx = 0, wy = 0;
    if (window_rect("nexus.touchtest", &wx, &wy)) {
        double tx = wx + 150, ty = wy + 120; struct ei_touch* t = f_ei_device_touch_new(d_touch);
        f_ei_touch_down(t, tx, ty); frame(d_touch); usleep(150000); f_ei_touch_motion(t, tx + 20, ty); frame(d_touch); usleep(150000); f_ei_touch_up(t); frame(d_touch); f_ei_touch_unref(t);
        out("EIS TOUCHED at=%d,%d window=%d,%d", (int)tx, (int)ty, wx, wy);
    } else out("EIS TOUCH no touch-test window");
    f_ei_device_pointer_motion_absolute(d_abs, 1120, 1040); frame(d_abs); usleep(300000);   /* the dock's Calculator */
    f_ei_device_button_button(d_abs, BTN_LEFT_, true); frame(d_abs); usleep(100000); f_ei_device_button_button(d_abs, BTN_LEFT_, false); frame(d_abs);
    out("EIS CLICKED"); sleep(5);
    int cx = 60, cy = 84; for (int i = 0; i < 20 && !window_rect("nexus.calculator", &cx, &cy); i++) usleep(250000);   /* where Aurora placed it */
    out("EIS CALCULATOR at=%d,%d", cx, cy);
    for (int t = 0; t < 1; t++) {
        f_ei_device_pointer_motion_absolute(d_abs, cx + 140, cy + 8); frame(d_abs); usleep(300000);   /* its header, above the controls */
        f_ei_device_button_button(d_abs, BTN_LEFT_, true); frame(d_abs); usleep(200000);
        for (int i = 0; i < 10; i++) { f_ei_device_pointer_motion(d_rel, 30, 15); frame(d_rel); usleep(60000); }
        usleep(300000); f_ei_device_button_button(d_abs, BTN_LEFT_, false); frame(d_abs); usleep(800000);
    }
    out("EIS DRAGGED");
    f_ei_device_scroll_discrete(d_rel, 0, 120); frame(d_rel); out("EIS SCROLLED");
    notes("/home/nexus/eis.txt");
    static const int keys[] = {KEY_E_, KEY_I_, KEY_S_};
    for (unsigned i = 0; i < 3; i++) { f_ei_device_keyboard_key(d_kbd, (uint32_t)keys[i], true); frame(d_kbd); usleep(40000); f_ei_device_keyboard_key(d_kbd, (uint32_t)keys[i], false); frame(d_kbd); usleep(40000); }
    usleep(300000);
    f_ei_device_keyboard_key(d_kbd, KEY_LEFTCTRL_, true); frame(d_kbd); f_ei_device_keyboard_key(d_kbd, KEY_S_, true); frame(d_kbd);
    f_ei_device_keyboard_key(d_kbd, KEY_S_, false); frame(d_kbd); f_ei_device_keyboard_key(d_kbd, KEY_LEFTCTRL_, false); frame(d_kbd);
    out("EIS TYPED"); sleep(2);
    out("EIS WAITING STOP");
    for (int i = 0; i < 600 && !disconnected; i++) { ei_pump(100); dbus_connection_read_write_dispatch(bus, 0); }
    out("EIS END disconnected=%d", disconnected);
    for (int i = 0; i < 20; i++) dbus_connection_read_write_dispatch(bus, 100);
    f_ei_unref(ei); return 0;
}
int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: eis-test notify|eis\n"); return 2; }
    DBusError e; dbus_error_init(&e); bus = dbus_bus_get(DBUS_BUS_SESSION, &e);
    if (!bus) { out("ERROR no session bus: %s", e.message); return 1; }
    dbus_connection_add_filter(bus, filter, NULL, NULL);
    if (!strcmp(argv[1], "notify")) return notify();
    if (!strcmp(argv[1], "eis")) return eis();
    return 2;
}
