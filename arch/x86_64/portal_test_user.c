/* portal-test: a client of the desktop portal (org.freedesktop.portal.Desktop on the session bus) for
 * tests/test_aurora_portal.py and by hand. Output lines start with "PT ".
 *   portal-test settings                     Settings ReadAll + ReadOne color-scheme
 *   portal-test watch SECONDS                print SettingChanged signals
 *   portal-test screenshot [interactive]     Screenshot -> response + uri
 *   portal-test open [multiple|directory] [/FOLDER]   FileChooser.OpenFile -> response + uris
 *   portal-test save NAME FOLDER             FileChooser.SaveFile
 *   portal-test inhibit FLAGS SECONDS        Inhibit (8 idle, 4 suspend), released by Request.Close
 *   portal-test openuri URI                  OpenURI.OpenURI
 *   portal-test openfile PATH                OpenURI.OpenFile (a descriptor of PATH: its content type picks the handler)
 *   portal-test notify TITLE BODY            Notification.AddNotification
 *   portal-test hostile                      malformed calls to the frontend and straight to the Aurora backend
 *   portal-test screencast-restore | remotedesktop   ScreenCast restore tokens / RemoteDesktop (tests/test_aurora_remotedesktop.py) */
#define _GNU_SOURCE
#include <dbus/dbus.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DEST "org.freedesktop.portal.Desktop"
#define OBJ "/org/freedesktop/portal/desktop"
static DBusConnection* bus;
static void out(const char* format, ...) { va_list l; va_start(l, format); printf("PT "); vprintf(format, l); printf("\n"); fflush(stdout); va_end(l); }
static uint64_t ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
static void print_value(DBusMessageIter* it, char* text, size_t size) {
    int type = dbus_message_iter_get_arg_type(it); size_t used = strlen(text);
    if (type == DBUS_TYPE_VARIANT) { DBusMessageIter v; dbus_message_iter_recurse(it, &v); print_value(&v, text, size); return; }
    if (type == DBUS_TYPE_STRING || type == DBUS_TYPE_OBJECT_PATH) { const char* s; dbus_message_iter_get_basic(it, &s); snprintf(text + used, size - used, "%s", s); return; }
    if (type == DBUS_TYPE_BOOLEAN) { dbus_bool_t b; dbus_message_iter_get_basic(it, &b); snprintf(text + used, size - used, "%s", b ? "true" : "false"); return; }
    if (type == DBUS_TYPE_UINT32) { dbus_uint32_t u; dbus_message_iter_get_basic(it, &u); snprintf(text + used, size - used, "%u", u); return; }
    if (type == DBUS_TYPE_DOUBLE) { double d; dbus_message_iter_get_basic(it, &d); snprintf(text + used, size - used, "%.3f", d); return; }
    if (type == DBUS_TYPE_STRUCT || type == DBUS_TYPE_ARRAY || type == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter sub; dbus_message_iter_recurse(it, &sub); snprintf(text + used, size - used, "%c", type == DBUS_TYPE_ARRAY ? '[' : '(');
        bool first = true; while (dbus_message_iter_get_arg_type(&sub) != DBUS_TYPE_INVALID) { if (!first) { used = strlen(text); snprintf(text + used, size - used, type == DBUS_TYPE_DICT_ENTRY ? "=" : ","); } first = false; print_value(&sub, text, size); dbus_message_iter_next(&sub); }
        used = strlen(text); snprintf(text + used, size - used, "%c", type == DBUS_TYPE_ARRAY ? ']' : ')'); return;
    }
    snprintf(text + used, size - used, "<%c>", type);
}
static void dump(const char* label, DBusMessage* m) {
    char text[8192] = ""; DBusMessageIter it;
    if (dbus_message_iter_init(m, &it)) do { if (text[0]) strncat(text, " ", sizeof(text) - strlen(text) - 1); print_value(&it, text, sizeof(text)); } while (dbus_message_iter_next(&it));
    out("%s %s", label, text);
}
static DBusMessage* call(DBusMessage* m, char* error, size_t size) {
    DBusError e; dbus_error_init(&e); DBusMessage* r = dbus_connection_send_with_reply_and_block(bus, m, 30000, &e); dbus_message_unref(m);
    if (!r) { snprintf(error, size, "%s: %s", e.name ? e.name : "?", e.message ? e.message : ""); dbus_error_free(&e); }
    return r;
}
static char request_path[256]; static bool responded; static dbus_uint32_t response_code; static char response_token[96]; static int response_streams;
static dbus_uint32_t response_devices, response_node;   /* RemoteDesktop.Start: devices, the first stream's node */
static DBusHandlerResult filter(DBusConnection* c, DBusMessage* m, void* data) {
    (void)c; (void)data;
    if (dbus_message_is_signal(m, "org.freedesktop.portal.Request", "Response") && !strcmp(dbus_message_get_path(m), request_path)) {
        DBusMessageIter it; dbus_message_iter_init(m, &it); dbus_message_iter_get_basic(&it, &response_code); responded = true; dump("RESPONSE", m);
        response_token[0] = 0; response_streams = 0; response_devices = 0; response_node = 0; DBusMessageIter dict, entry, v;   /* ScreenCast.Start: restore_token, streams */
        if (dbus_message_iter_next(&it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY) for (dbus_message_iter_recurse(&it, &dict); dbus_message_iter_get_arg_type(&dict) == DBUS_TYPE_DICT_ENTRY; dbus_message_iter_next(&dict)) {
            const char* key; dbus_message_iter_recurse(&dict, &entry); dbus_message_iter_get_basic(&entry, &key); dbus_message_iter_next(&entry); dbus_message_iter_recurse(&entry, &v);
            if (!strcmp(key, "restore_token") && dbus_message_iter_get_arg_type(&v) == DBUS_TYPE_STRING) { const char* s; dbus_message_iter_get_basic(&v, &s); snprintf(response_token, sizeof(response_token), "%s", s); }
            if (!strcmp(key, "streams") && dbus_message_iter_get_arg_type(&v) == DBUS_TYPE_ARRAY) { DBusMessageIter a, st; for (dbus_message_iter_recurse(&v, &a); dbus_message_iter_get_arg_type(&a) == DBUS_TYPE_STRUCT; dbus_message_iter_next(&a)) {
                if (!response_streams++) { dbus_message_iter_recurse(&a, &st); if (dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_UINT32) dbus_message_iter_get_basic(&st, &response_node); } } }
            if (!strcmp(key, "devices") && dbus_message_iter_get_arg_type(&v) == DBUS_TYPE_UINT32) dbus_message_iter_get_basic(&v, &response_devices);
        }
    } else if (dbus_message_is_signal(m, "org.freedesktop.portal.Settings", "SettingChanged")) dump("SETTING-CHANGED", m);
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}
static const char* token(void) { static char t[32]; snprintf(t, sizeof(t), "pt%ld_%llu", (long)getpid(), (unsigned long long)ms()); return t; }
static void expect_request(const char* tok) {   /* /org/freedesktop/portal/desktop/request/SENDER/TOKEN */
    char sender[128]; snprintf(sender, sizeof(sender), "%s", dbus_bus_get_unique_name(bus) + 1); for (char* p = sender; *p; p++) if (*p == '.') *p = '_';
    snprintf(request_path, sizeof(request_path), "/org/freedesktop/portal/desktop/request/%s/%s", sender, tok);
    char match[400]; snprintf(match, sizeof(match), "type='signal',interface='org.freedesktop.portal.Request',member='Response',path='%s'", request_path);
    dbus_bus_add_match(bus, match, NULL); responded = false;
}
static void wait_response(int seconds) {
    uint64_t end = ms() + (uint64_t)seconds * 1000;
    while (!responded && ms() < end && dbus_connection_read_write_dispatch(bus, 200)) {}
    if (!responded) out("RESPONSE TIMEOUT");
}
static void dict_entry_s(DBusMessageIter* dict, const char* key, const char* value) {
    DBusMessageIter e, v; dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &e); dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&e, DBUS_TYPE_VARIANT, "s", &v); dbus_message_iter_append_basic(&v, DBUS_TYPE_STRING, &value); dbus_message_iter_close_container(&e, &v); dbus_message_iter_close_container(dict, &e);
}
static void dict_entry_b(DBusMessageIter* dict, const char* key, bool value) {
    DBusMessageIter e, v; dbus_bool_t b = value; dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &e); dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&e, DBUS_TYPE_VARIANT, "b", &v); dbus_message_iter_append_basic(&v, DBUS_TYPE_BOOLEAN, &b); dbus_message_iter_close_container(&e, &v); dbus_message_iter_close_container(dict, &e);
}
static void dict_entry_ay(DBusMessageIter* dict, const char* key, const char* path) {
    DBusMessageIter e, v, a; dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &e); dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&e, DBUS_TYPE_VARIANT, "ay", &v); dbus_message_iter_open_container(&v, DBUS_TYPE_ARRAY, "y", &a);
    const char* bytes = path; dbus_message_iter_append_fixed_array(&a, DBUS_TYPE_BYTE, &bytes, (int)strlen(path) + 1);
    dbus_message_iter_close_container(&v, &a); dbus_message_iter_close_container(&e, &v); dbus_message_iter_close_container(dict, &e);
}
static void dict_entry_u(DBusMessageIter* dict, const char* key, dbus_uint32_t value) {
    DBusMessageIter e, v; dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &e); dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&e, DBUS_TYPE_VARIANT, "u", &v); dbus_message_iter_append_basic(&v, DBUS_TYPE_UINT32, &value); dbus_message_iter_close_container(&e, &v); dbus_message_iter_close_container(dict, &e);
}
/* portal-test screencast-restore: ScreenCast with persist_mode 2 (the picker asks), then again with the restore token it
 * returned (no picker: the same source at once), then the used token again (refused: the picker asks again) - desk3. */
static bool screencast_once(const char* restore, int picker_seconds, char* token_out, size_t size, int* streams) {
    char error[600], session[300], sender[128], stok[40]; static int n; snprintf(stok, sizeof(stok), "s%ld_%d", (long)getpid(), ++n);
    snprintf(sender, sizeof(sender), "%s", dbus_bus_get_unique_name(bus) + 1); for (char* p = sender; *p; p++) if (*p == '.') *p = '_';
    snprintf(session, sizeof(session), "/org/freedesktop/portal/desktop/session/%s/%s", sender, stok);
    for (int step = 0; step < 3; step++) {
        const char* tok = token(); expect_request(tok); DBusMessage* m; DBusMessageIter it, dict; const char* sp = session; const char* parent = "";
        static const char* const methods[] = {"CreateSession", "SelectSources", "Start"};
        m = dbus_message_new_method_call(DEST, OBJ, "org.freedesktop.portal.ScreenCast", methods[step]); dbus_message_iter_init_append(m, &it);
        if (step) dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &sp);
        if (step == 2) dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &parent);
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict); dict_entry_s(&dict, "handle_token", tok);
        if (step == 0) dict_entry_s(&dict, "session_handle_token", stok);
        if (step == 1) { dict_entry_u(&dict, "types", 1); dict_entry_u(&dict, "persist_mode", 2); if (restore && *restore) dict_entry_s(&dict, "restore_token", restore); }
        dbus_message_iter_close_container(&it, &dict);
        DBusMessage* r = call(m, error, sizeof(error)); if (!r) { out("SCREENCAST %s ERROR %s", methods[step], error); return false; } dbus_message_unref(r);
        wait_response(step == 2 ? picker_seconds : 20);
        if (!responded || response_code) { out("SCREENCAST %s response=%u", methods[step], responded ? response_code : 99); return false; }
    }
    snprintf(token_out, size, "%s", response_token); *streams = response_streams;
    DBusMessage* close = dbus_message_new_method_call(DEST, session, "org.freedesktop.portal.Session", "Close"); DBusMessage* r = call(close, error, sizeof(error)); if (r) dbus_message_unref(r);
    return true;
}
static int screencast_restore(void) {
    char first[96] = "", second[96] = "", third[96] = ""; int s1 = 0, s2 = 0, s3 = 0; uint64_t t0;
    bool ok1 = screencast_once(NULL, 120, first, sizeof(first), &s1); out("SCREENCAST FIRST ok=%d streams=%d token=%s", ok1, s1, first[0] ? first : "-");
    if (!ok1 || !first[0]) return 1;
    t0 = ms(); bool ok2 = screencast_once(first, 15, second, sizeof(second), &s2); out("SCREENCAST RESTORED ok=%d streams=%d ms=%llu new_token=%d", ok2, s2, (unsigned long long)(ms() - t0), second[0] && strcmp(second, first) != 0);
    t0 = ms(); bool ok3 = screencast_once(first, 120, third, sizeof(third), &s3); out("SCREENCAST REUSED ok=%d streams=%d ms=%llu", ok3, s3, (unsigned long long)(ms() - t0));
    return ok2 ? 0 : 1;
}
/* portal-test remotedesktop: RemoteDesktop (keyboard + pointer) sharing the screen too (ScreenCast.SelectSources on the
 * same session), persist_mode 2. Run 1 (the picker asks): the dock's Calculator clicked by absolute position (1120,1040),
 * its window (60,84) dragged by relative motion (+300,+150), a wheel step, Notes started on /home/nexus/rdtest.txt
 * and typed into (keycodes "remote", keysyms "OK!") and saved with Ctrl+S, hostile calls. Run 2 with the restore
 * token: no picker; Shift pressed and left down when the session closes (the backend releases it) - desk3. */
static bool rd_session(const char* restore, int picker_seconds, char* session, size_t size) {
    char error[600], sender[128], stok[40]; static int n; snprintf(stok, sizeof(stok), "rd%ld_%d", (long)getpid(), ++n);
    snprintf(sender, sizeof(sender), "%s", dbus_bus_get_unique_name(bus) + 1); for (char* p = sender; *p; p++) if (*p == '.') *p = '_';
    snprintf(session, size, "/org/freedesktop/portal/desktop/session/%s/%s", sender, stok);
    static const char* const ifaces[] = {"org.freedesktop.portal.RemoteDesktop", "org.freedesktop.portal.RemoteDesktop", "org.freedesktop.portal.ScreenCast", "org.freedesktop.portal.RemoteDesktop"};
    static const char* const methods[] = {"CreateSession", "SelectDevices", "SelectSources", "Start"};
    for (int step = 0; step < 4; step++) {
        const char* tok = token(); expect_request(tok); DBusMessageIter it, dict; const char* sp = session; const char* parent = "";
        DBusMessage* m = dbus_message_new_method_call(DEST, OBJ, ifaces[step], methods[step]); dbus_message_iter_init_append(m, &it);
        if (step) dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &sp);
        if (step == 3) dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &parent);
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict); dict_entry_s(&dict, "handle_token", tok);
        if (step == 0) dict_entry_s(&dict, "session_handle_token", stok);
        if (step == 1) { dict_entry_u(&dict, "types", 3); dict_entry_u(&dict, "persist_mode", 2); if (restore && *restore) dict_entry_s(&dict, "restore_token", restore); }
        if (step == 2) dict_entry_u(&dict, "types", 1);
        dbus_message_iter_close_container(&it, &dict);
        DBusMessage* r = call(m, error, sizeof(error)); if (!r) { out("RD %s ERROR %s", methods[step], error); return false; } dbus_message_unref(r);
        wait_response(step == 3 ? picker_seconds : 20);
        if (!responded || response_code) { out("RD %s response=%u", methods[step], responded ? response_code : 99); return false; }
    }
    return true;
}
static bool rd_call(const char* dest, const char* session, const char* member, const char* types, ...) {   /* types: u i d */
    char error[600]; DBusMessageIter it, dict; va_list l; va_start(l, types);
    DBusMessage* m = dbus_message_new_method_call(dest, OBJ, !strcmp(dest, DEST) ? "org.freedesktop.portal.RemoteDesktop" : "org.freedesktop.impl.portal.RemoteDesktop", member);
    dbus_message_iter_init_append(m, &it); dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &session);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict); dbus_message_iter_close_container(&it, &dict);
    for (const char* t = types; *t; t++) {
        if (*t == 'u') { dbus_uint32_t v = va_arg(l, unsigned); dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &v); }
        else if (*t == 'i') { dbus_int32_t v = va_arg(l, int); dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &v); }
        else { double v = va_arg(l, double); dbus_message_iter_append_basic(&it, DBUS_TYPE_DOUBLE, &v); }
    }
    va_end(l);
    DBusMessage* r = call(m, error, sizeof(error)); if (!r) { out("RD %s ERROR %s", member, error); return false; }
    dbus_message_unref(r); return true;
}
static void rd_close_session(const char* session) {
    char error[600]; DBusMessage* close = dbus_message_new_method_call(DEST, session, "org.freedesktop.portal.Session", "Close"); DBusMessage* r = call(close, error, sizeof(error)); if (r) dbus_message_unref(r);
}
static void rd_tap(const char* session, int code) { rd_call(DEST, session, "NotifyKeyboardKeycode", "iu", code, 1u); usleep(30000); rd_call(DEST, session, "NotifyKeyboardKeycode", "iu", code, 0u); usleep(30000); }
static void rd_tap_sym(const char* session, int sym) { rd_call(DEST, session, "NotifyKeyboardKeysym", "iu", sym, 1u); usleep(30000); rd_call(DEST, session, "NotifyKeyboardKeysym", "iu", sym, 0u); usleep(30000); }
static int remotedesktop(void) {
    char session[300], token1[96] = ""; enum { BTN_LEFT_ = 272, KEY_LEFTSHIFT_ = 42, KEY_LEFTCTRL_ = 29, KEY_S_ = 31 };
    bool ok = rd_session(NULL, 120, session, sizeof(session));
    snprintf(token1, sizeof(token1), "%s", response_token); dbus_uint32_t node = response_node;
    out("RD STARTED ok=%d devices=%u streams=%d node=%u token=%s", ok, response_devices, response_streams, node, token1[0] ? token1 : "-");
    if (!ok) return 1;
    bool before = rd_call(DEST, session, "NotifyPointerMotionAbsolute", "udd", node, 1120.0, 1040.0); usleep(300000);   /* the dock's Calculator */
    rd_call(DEST, session, "NotifyPointerButton", "iu", BTN_LEFT_, 1u); usleep(100000); rd_call(DEST, session, "NotifyPointerButton", "iu", BTN_LEFT_, 0u);
    out("RD CLICKED ok=%d", before); sleep(5);
    /* its title bar: Aurora cascades new windows (60,84), (88,108), ... and the picker may have been the first: a drag at
     * the second place, then at the first (after a move the other point is on the desktop or in the window's content) */
    static const double title[2][2] = {{88 + 140, 108 + 8}, {60 + 140, 84 + 8}};
    for (int t = 0; t < 2; t++) {
        rd_call(DEST, session, "NotifyPointerMotionAbsolute", "udd", node, title[t][0], title[t][1]); usleep(300000);
        rd_call(DEST, session, "NotifyPointerButton", "iu", BTN_LEFT_, 1u); usleep(200000);
        for (int i = 0; i < 10; i++) { rd_call(DEST, session, "NotifyPointerMotion", "dd", 30.0, 15.0); usleep(60000); }
        usleep(300000); rd_call(DEST, session, "NotifyPointerButton", "iu", BTN_LEFT_, 0u); usleep(800000);
    }
    out("RD DRAGGED"); sleep(1);
    out("RD SCROLL ok=%d", rd_call(DEST, session, "NotifyPointerAxisDiscrete", "ui", 0u, 1));
    pid_t pid = fork();
    if (!pid) { execl("/bin/aurora-app", "aurora-app", "notes", "/home/nexus/rdtest.txt", (char*)NULL); _exit(127); }
    sleep(7);   /* Notes opens with the focus */
    static const int remote_keys[] = {19, 18, 50, 24, 20, 18};   /* r e m o t e */
    for (unsigned i = 0; i < sizeof(remote_keys) / sizeof(*remote_keys); i++) rd_tap(session, remote_keys[i]);
    rd_tap_sym(session, 'O'); rd_tap_sym(session, 'K'); rd_tap_sym(session, '!');
    usleep(300000); rd_call(DEST, session, "NotifyKeyboardKeycode", "iu", KEY_LEFTCTRL_, 1u); rd_tap(session, KEY_S_); rd_call(DEST, session, "NotifyKeyboardKeycode", "iu", KEY_LEFTCTRL_, 0u);
    out("RD TYPED"); sleep(2);
    /* hostile: straight to the backend (not the frontend's connection), values out of range */
    bool direct = rd_call("org.freedesktop.impl.portal.desktop.aurora", session, "NotifyKeyboardKeycode", "iu", 30, 1u);
    out("RD HOSTILE direct-to-backend %s", direct ? "FAIL accepted" : "PASS refused");
    rd_call(DEST, session, "NotifyKeyboardKeycode", "iu", 4096, 1u); rd_call(DEST, session, "NotifyPointerButton", "iu", 1, 1u);
    rd_call(DEST, session, "NotifyPointerMotionAbsolute", "udd", 999999u, 10.0, 10.0); rd_call(DEST, session, "NotifyPointerMotion", "dd", 1e300, 0.0);
    rd_call(DEST, session, "NotifyKeyboardKeysym", "iu", 0x20ac, 1u);   /* the euro sign: not on the US layout */
    out("RD HOSTILE DONE");
    rd_close_session(session); sleep(1);
    if (!token1[0]) return 1;
    uint64_t t0 = ms(); bool ok2 = rd_session(token1, 15, session, sizeof(session));
    out("RD RESTORED ok=%d devices=%u streams=%d ms=%llu", ok2, response_devices, response_streams, (unsigned long long)(ms() - t0));
    if (ok2) { rd_call(DEST, session, "NotifyKeyboardKeycode", "iu", KEY_LEFTSHIFT_, 1u); usleep(200000); rd_close_session(session); }   /* Shift left down */
    out("RD DONE"); return ok2 ? 0 : 1;
}
/* a call straight to the backend that has to ask the user: its dialog is closed from outside, as the frontend does; only
 * then it answers, with "ended" (2) - an answer of 0 was given without asking */
static void must_ask(const char* name, DBusMessage* m, const char* handle) {
    char error[600]; DBusPendingCall* pending = NULL; dbus_connection_send_with_reply(bus, m, &pending, 30000); dbus_message_unref(m); dbus_connection_flush(bus);
    usleep(1500000);   /* the dialog is up */
    DBusMessage* r = call(dbus_message_new_method_call("org.freedesktop.impl.portal.desktop.aurora", handle, "org.freedesktop.impl.portal.Request", "Close"), error, sizeof(error)); if (r) dbus_message_unref(r);
    dbus_pending_call_block(pending); r = dbus_pending_call_steal_reply(pending); dbus_pending_call_unref(pending);
    dbus_uint32_t code = 77; if (r && dbus_message_get_type(r) == DBUS_MESSAGE_TYPE_METHOD_RETURN) { DBusMessageIter ri; dbus_message_iter_init(r, &ri); dbus_message_iter_get_basic(&ri, &code); }
    out("HOSTILE %s %s response=%u", name, code == 2 ? "PASS" : "FAIL", code); if (r) dbus_message_unref(r);
}
/* what only the frontend may say - "the user has allowed it", restore data - from another program of the session */
static void unasked(void) {
    const char *dest = "org.freedesktop.impl.portal.desktop.aurora", *handle = "/org/freedesktop/portal/desktop/request/x/hostile3", *none = "", *session = "/org/freedesktop/portal/desktop/session/x/hostile";
    DBusMessageIter it, dict; char error[600]; DBusMessage *r, *m = dbus_message_new_method_call(dest, OBJ, "org.freedesktop.impl.portal.Screenshot", "Screenshot"); dbus_message_iter_init_append(m, &it);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &handle); dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &none); dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &none);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict); dict_entry_b(&dict, "interactive", false); dict_entry_b(&dict, "permission_store_checked", true); dbus_message_iter_close_container(&it, &dict);
    must_ask("stored-permission-from-a-stranger", m, handle);
    static const char* const steps[] = {"CreateSession", "SelectDevices", "Start"};   /* keyboard and pointer: needs no PipeWire */
    for (int step = 0; step < 3; step++) {
        m = dbus_message_new_method_call(dest, OBJ, "org.freedesktop.impl.portal.RemoteDesktop", steps[step]); dbus_message_iter_init_append(m, &it);
        dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &handle); dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &session); dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &none);
        if (step == 2) dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &none);
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict);
        if (step == 1) {
            const char *key = "restore_data", *vendor = "aurora", *data = "devices 3"; dbus_uint32_t version = 1; DBusMessageIter e, v, st, inner; dict_entry_u(&dict, "types", 3);
            dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &e); dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &key); dbus_message_iter_open_container(&e, DBUS_TYPE_VARIANT, "(suv)", &v);
            dbus_message_iter_open_container(&v, DBUS_TYPE_STRUCT, NULL, &st); dbus_message_iter_append_basic(&st, DBUS_TYPE_STRING, &vendor); dbus_message_iter_append_basic(&st, DBUS_TYPE_UINT32, &version);
            dbus_message_iter_open_container(&st, DBUS_TYPE_VARIANT, "s", &inner); dbus_message_iter_append_basic(&inner, DBUS_TYPE_STRING, &data); dbus_message_iter_close_container(&st, &inner);
            dbus_message_iter_close_container(&v, &st); dbus_message_iter_close_container(&e, &v); dbus_message_iter_close_container(&dict, &e);
        }
        dbus_message_iter_close_container(&it, &dict);
        if (step == 2) { must_ask("restore-data-from-a-stranger", m, handle); break; }
        r = call(m, error, sizeof(error)); if (!r) { out("HOSTILE restore-data-from-a-stranger FAIL %s: %s", steps[step], error); return; } else dbus_message_unref(r);
    }
    r = call(dbus_message_new_method_call(dest, session, "org.freedesktop.impl.portal.Session", "Close"), error, sizeof(error)); if (r) dbus_message_unref(r); else out("HOSTILE session-close FAIL %s", error);
}
static void hostile(void) {
    char error[600]; const char* s = "x"; dbus_uint32_t u = 99;
    struct { const char* dest; const char* path; const char* iface; const char* member; } calls[] = {
        {"org.freedesktop.impl.portal.desktop.aurora", OBJ, "org.freedesktop.impl.portal.Screenshot", "Screenshot"},
        {"org.freedesktop.impl.portal.desktop.aurora", OBJ, "org.freedesktop.impl.portal.FileChooser", "OpenFile"},
        {"org.freedesktop.impl.portal.desktop.aurora", OBJ, "org.freedesktop.impl.portal.Settings", "Read"},
        {"org.freedesktop.impl.portal.desktop.aurora", OBJ, "org.freedesktop.impl.portal.Inhibit", "Inhibit"},
        {"org.freedesktop.impl.portal.desktop.aurora", OBJ, "org.freedesktop.impl.portal.Access", "AccessDialog"},
        {"org.freedesktop.impl.portal.desktop.aurora", OBJ, "org.freedesktop.impl.portal.Notification", "AddNotification"}};
    for (unsigned i = 0; i < sizeof(calls) / sizeof(*calls); i++) {   /* wrong signatures straight to the backend */
        DBusMessage* m = dbus_message_new_method_call(calls[i].dest, calls[i].path, calls[i].iface, calls[i].member);
        dbus_message_append_args(m, DBUS_TYPE_STRING, &s, DBUS_TYPE_UINT32, &u, DBUS_TYPE_INVALID);
        DBusMessage* r = call(m, error, sizeof(error));
        out("HOSTILE %s.%s %s %s", strrchr(calls[i].iface, '.') + 1, calls[i].member, !r && strstr(error, "InvalidArgs") ? "PASS" : "FAIL", r ? "accepted" : error); if (r) dbus_message_unref(r);
    }
    /* a FileChooser call with a bad handle path and a current_folder without its NUL */
    DBusMessage* m = dbus_message_new_method_call("org.freedesktop.impl.portal.desktop.aurora", OBJ, "org.freedesktop.impl.portal.FileChooser", "OpenFile");
    const char *handle = "/org/freedesktop/portal/desktop/request/x/hostile1", *app = "", *parent = "", *title = "hostile";
    DBusMessageIter it, dict; dbus_message_iter_init_append(m, &it);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &handle); dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &app);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &parent); dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &title);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict);
    { DBusMessageIter e, v, a; const char* key = "current_folder"; dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &e); dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &key);
      dbus_message_iter_open_container(&e, DBUS_TYPE_VARIANT, "ay", &v); dbus_message_iter_open_container(&v, DBUS_TYPE_ARRAY, "y", &a);
      const char* bytes = "/etc/../root"; dbus_message_iter_append_fixed_array(&a, DBUS_TYPE_BYTE, &bytes, 12); dbus_message_iter_close_container(&v, &a);
      dbus_message_iter_close_container(&e, &v); dbus_message_iter_close_container(&dict, &e); }
    dict_entry_s(&dict, "accept_label", "_Op\x01en"); dbus_message_iter_close_container(&it, &dict);
    must_ask("request-closed-mid-dialog", m, handle); unasked();
    /* a long reason and application name go on to logind, cut inside a character: the backend must live on */
    static char wide[600]; for (unsigned i = 0; i + 3 < sizeof(wide); i += 3) memcpy(wide + i, "\xE0\xA4\x95", 3);
    static char far[400]; snprintf(far, sizeof(far), "/org/freedesktop/portal/desktop/request/x/"); memset(far + strlen(far), 'h', 300);
    const char *paths[] = {"/org/freedesktop/portal/desktop/request/x/hostile2", far}, *names[] = {"wide-inhibit-reason", "over-long-handle"}; app = wide;
    for (int i = 0; i < 2; i++) {
        m = dbus_message_new_method_call("org.freedesktop.impl.portal.desktop.aurora", OBJ, "org.freedesktop.impl.portal.Inhibit", "Inhibit"); u = 8; dbus_message_iter_init_append(m, &it);
        dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &paths[i]); dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &app);
        dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &parent); dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &u);
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict); dict_entry_s(&dict, "reason", wide); dbus_message_iter_close_container(&it, &dict);
        DBusMessage* r = call(m, error, sizeof(error)); out("HOSTILE %s %s %s", names[i], i ? (!r && strstr(error, "LimitsExceeded") ? "PASS" : "FAIL") : r ? "PASS" : "FAIL", r ? "accepted" : error);
        if (!r) continue;
        dbus_message_unref(r); r = call(dbus_message_new_method_call("org.freedesktop.impl.portal.desktop.aurora", paths[i], "org.freedesktop.impl.portal.Request", "Close"), error, sizeof(error)); if (r) dbus_message_unref(r); else out("HOSTILE inhibit-close FAIL %s", error);
    }
    out("HOSTILE DONE");
}
int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: portal-test settings|watch S|screenshot [interactive]|open [multiple|directory]|save NAME FOLDER|inhibit FLAGS S|openuri URI|openfile PATH|notify T B|hostile\n"); return 2; }
    DBusError e; dbus_error_init(&e); bus = dbus_bus_get(DBUS_BUS_SESSION, &e);
    if (!bus) { out("ERROR no session bus: %s", e.message); return 1; }
    dbus_connection_add_filter(bus, filter, NULL, NULL);
    char error[600]; const char* cmd = argv[1];
    if (!strcmp(cmd, "settings")) {
        DBusMessage* m = dbus_message_new_method_call(DEST, OBJ, "org.freedesktop.portal.Settings", "ReadAll");
        DBusMessageIter it, arr; dbus_message_iter_init_append(m, &it); dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &arr);
        const char* ns = "org.freedesktop.appearance"; dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &ns); ns = "org.gnome.desktop.*"; dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &ns);
        dbus_message_iter_close_container(&it, &arr);
        DBusMessage* r = call(m, error, sizeof(error)); if (r) { dump("READALL", r); dbus_message_unref(r); } else out("READALL ERROR %s", error);
        const char *n2 = "org.freedesktop.appearance", *key = "color-scheme";
        m = dbus_message_new_method_call(DEST, OBJ, "org.freedesktop.portal.Settings", "ReadOne"); dbus_message_append_args(m, DBUS_TYPE_STRING, &n2, DBUS_TYPE_STRING, &key, DBUS_TYPE_INVALID);
        r = call(m, error, sizeof(error)); if (r) { dump("READONE color-scheme", r); dbus_message_unref(r); } else out("READONE ERROR %s", error);
        key = "no-such-key"; m = dbus_message_new_method_call(DEST, OBJ, "org.freedesktop.portal.Settings", "ReadOne"); dbus_message_append_args(m, DBUS_TYPE_STRING, &n2, DBUS_TYPE_STRING, &key, DBUS_TYPE_INVALID);
        r = call(m, error, sizeof(error)); out("READONE unknown %s", r ? "accepted" : error); if (r) dbus_message_unref(r);
        return 0;
    }
    if (!strcmp(cmd, "screencast-restore")) return screencast_restore();
    if (!strcmp(cmd, "remotedesktop")) return remotedesktop();
    if (!strcmp(cmd, "watch") && argc > 2) {
        dbus_bus_add_match(bus, "type='signal',interface='org.freedesktop.portal.Settings',member='SettingChanged'", NULL); out("WATCHING");
        uint64_t end = ms() + (uint64_t)atoi(argv[2]) * 1000; while (ms() < end && dbus_connection_read_write_dispatch(bus, 200)) {}
        out("WATCH END"); return 0;
    }
    if (!strcmp(cmd, "screenshot") || !strcmp(cmd, "open") || !strcmp(cmd, "save") || !strcmp(cmd, "openuri") || (!strcmp(cmd, "openfile") && argc > 2)) {
        const char* tok = token(); expect_request(tok); const char* parent = "";
        DBusMessage* m; DBusMessageIter it, dict;
        if (!strcmp(cmd, "screenshot")) { m = dbus_message_new_method_call(DEST, OBJ, "org.freedesktop.portal.Screenshot", "Screenshot"); dbus_message_iter_init_append(m, &it); dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &parent); }
        else if (!strcmp(cmd, "openuri")) { m = dbus_message_new_method_call(DEST, OBJ, "org.freedesktop.portal.OpenURI", "OpenURI"); dbus_message_iter_init_append(m, &it); dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &parent);
            const char* uri = argc > 2 ? argv[2] : "file:///etc/hostname"; dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &uri); }
        else if (!strcmp(cmd, "openfile")) {   /* OpenURI with a file URI asks for x-scheme-handler/file; files go by descriptor */
            int fd = open(argv[2], O_RDONLY | O_CLOEXEC); if (fd < 0) { out("openfile ERROR %s", strerror(errno)); return 0; }
            m = dbus_message_new_method_call(DEST, OBJ, "org.freedesktop.portal.OpenURI", "OpenFile"); dbus_message_iter_init_append(m, &it);
            dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &parent); dbus_message_iter_append_basic(&it, DBUS_TYPE_UNIX_FD, &fd); }
        else { m = dbus_message_new_method_call(DEST, OBJ, "org.freedesktop.portal.FileChooser", !strcmp(cmd, "save") ? "SaveFile" : "OpenFile"); dbus_message_iter_init_append(m, &it);
            const char* title = !strcmp(cmd, "save") ? "Save Report" : "Open Report"; dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &parent); dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &title); }
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict); dict_entry_s(&dict, "handle_token", tok);
        if (!strcmp(cmd, "screenshot")) dict_entry_b(&dict, "interactive", argc > 2 && !strcmp(argv[2], "interactive"));
        for (int i = 2; !strcmp(cmd, "open") && i < argc; i++) {   /* multiple | directory | /first/folder */
            if (argv[i][0] == '/') dict_entry_ay(&dict, "current_folder", argv[i]); else dict_entry_b(&dict, !strcmp(argv[i], "multiple") ? "multiple" : "directory", true); }
        if (!strcmp(cmd, "save") && argc > 3) { dict_entry_s(&dict, "current_name", argv[2]); dict_entry_ay(&dict, "current_folder", argv[3]); }
        dbus_message_iter_close_container(&it, &dict);
        DBusMessage* r = call(m, error, sizeof(error)); if (!r) { out("%s ERROR %s", cmd, error); return 0; }
        dump("HANDLE", r); dbus_message_unref(r);
        wait_response(180); return 0;
    }
    if (!strcmp(cmd, "inhibit") && argc > 3) {
        const char* tok = token(); const char* window = ""; dbus_uint32_t flags = (dbus_uint32_t)atoi(argv[2]);
        DBusMessage* m = dbus_message_new_method_call(DEST, OBJ, "org.freedesktop.portal.Inhibit", "Inhibit"); DBusMessageIter it, dict; dbus_message_iter_init_append(m, &it);
        dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &window); dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &flags);
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict); dict_entry_s(&dict, "handle_token", tok); dict_entry_s(&dict, "reason", "portal-test video"); dbus_message_iter_close_container(&it, &dict);
        DBusMessage* r = call(m, error, sizeof(error)); if (!r) { out("INHIBIT ERROR %s", error); return 0; }
        const char* path = NULL; DBusError e2; dbus_error_init(&e2); dbus_message_get_args(r, &e2, DBUS_TYPE_OBJECT_PATH, &path, DBUS_TYPE_INVALID); dbus_error_free(&e2);
        char handle[256]; snprintf(handle, sizeof(handle), "%s", path ? path : ""); dbus_message_unref(r); out("INHIBIT HANDLE %s", handle);
        sleep((unsigned)atoi(argv[3]));
        DBusMessage* c = dbus_message_new_method_call(DEST, handle, "org.freedesktop.portal.Request", "Close"); r = call(c, error, sizeof(error));
        out("INHIBIT CLOSED %s", r ? "ok" : error); if (r) dbus_message_unref(r); return 0;
    }
    if (!strcmp(cmd, "notify") && argc > 3) {
        const char* id = "portal-test-1"; DBusMessage* m = dbus_message_new_method_call(DEST, OBJ, "org.freedesktop.portal.Notification", "AddNotification"); DBusMessageIter it, dict;
        dbus_message_iter_init_append(m, &it); dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &id); dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict);
        dict_entry_s(&dict, "title", argv[2]); dict_entry_s(&dict, "body", argv[3]); dbus_message_iter_close_container(&it, &dict);
        DBusMessage* r = call(m, error, sizeof(error)); out("NOTIFY %s", r ? "ok" : error); if (r) dbus_message_unref(r); return 0;
    }
    if (!strcmp(cmd, "hostile")) { hostile(); return 0; }
    fprintf(stderr, "portal-test: unknown command\n"); return 2;
}
