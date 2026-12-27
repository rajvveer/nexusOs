/* ScreenCast for xdg-desktop-portal-aurora: see nexus_screencast.h. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <linux/uinput.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include <libeis.h>
#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/buffers.h>
#include <spa/buffer/meta.h>
#include <spa/pod/builder.h>
#include "nexus_screencast.h"
#include "nexus_text.h"

#define I_SESSION "org.freedesktop.impl.portal.Session"
#define I_REQUEST "org.freedesktop.impl.portal.Request"
#define SOURCE_MONITOR 1u
#define SOURCE_WINDOW 2u
#define CURSOR_HIDDEN 1u
#define CURSOR_EMBEDDED 2u
#define MAX_SESSIONS 8
#define MAX_STREAMS 4
#define MAX_OUTPUTS 8
#define MAX_WINDOWS 128
#define START_TIMEOUT_MS 15000

static void note(const char* format, ...) {
    char line[700]; int n = snprintf(line, sizeof(line), "[64] AURORA SCREENCAST "); va_list list; va_start(list, format);
    int m = vsnprintf(line + n, sizeof(line) - (size_t)n - 1, format, list); va_end(list);
    size_t length = m < 0 ? (size_t)n : strlen(line); if (length > sizeof(line) - 2) length = sizeof(line) - 2; line[length++] = '\n'; if (write(2, line, length) < 0) {}
}
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
/* desk3b: what a captured frame costs - the whole system's busy time (/proc/stat, every CPU: the browser, Aurora, PipeWire,
 * this backend) and this process's own, both divided by the frames delivered; logged when a stream ends. */
static uint64_t system_busy_ms(void) {
    FILE* f = fopen("/proc/stat", "re"); unsigned long long v[8] = {0}; uint64_t busy = 0;
    if (f && fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) >= 4) {
        long hz = sysconf(_SC_CLK_TCK); busy = (v[0] + v[1] + v[2] + v[5] + v[6] + v[7]) * 1000ull / (uint64_t)(hz > 0 ? hz : 100);
    }
    if (f) fclose(f);
    return busy;
}
static uint64_t self_cpu_us(void) {
    struct rusage u; if (getrusage(RUSAGE_SELF, &u)) return 0;
    return (uint64_t)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1000000ull + (uint64_t)(u.ru_utime.tv_usec + u.ru_stime.tv_usec);
}

/* ---------------------------------------------------------------- libpipewire, loaded on first use */
#define PW_FUNCS(X) X(pw_init) X(pw_loop_new) X(pw_context_new) X(pw_context_connect) X(pw_properties_new) X(pw_stream_new) \
    X(pw_stream_add_listener) X(pw_stream_connect) X(pw_stream_get_node_id) X(pw_stream_update_params) X(pw_stream_dequeue_buffer) \
    X(pw_stream_queue_buffer) X(pw_stream_destroy) X(pw_stream_state_as_string) X(pw_core_disconnect)
#define PW_DECLARE(name) static __typeof__(name)* p_##name;
PW_FUNCS(PW_DECLARE)
static bool pw_ready, pw_failed;
static struct pw_loop* pw_main;
static struct pw_context* pw_ctx;
static struct pw_core* pw_conn;
static struct spa_hook core_listener;
static bool pw_core_broken;
static void core_error(void* data, uint32_t id, int seq, int res, const char* message) {
    (void)data; (void)seq; note("PipeWire error id=%u res=%d %s", id, res, message ? message : "");
    if (id == PW_ID_CORE && res == -EPIPE) pw_core_broken = true;
}
static const struct pw_core_events core_events = {PW_VERSION_CORE_EVENTS, .error = core_error};
static bool pipewire_up(void) {
    if (pw_ready && !pw_core_broken) return true;
    if (pw_failed) return false;
    if (!pw_ready) {
        void* lib = dlopen("libpipewire-0.3.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!lib) { note("PipeWire unavailable: %s", dlerror()); pw_failed = true; return false; }
#define PW_RESOLVE(name) if (!(p_##name = (__typeof__(name)*)dlsym(lib, #name))) { note("PipeWire lacks %s", #name); pw_failed = true; return false; }
        PW_FUNCS(PW_RESOLVE)
        p_pw_init(NULL, NULL);
        pw_main = p_pw_loop_new(NULL); if (!pw_main) { pw_failed = true; return false; }
        pw_loop_enter(pw_main);
        pw_ctx = p_pw_context_new(pw_main, NULL, 0); if (!pw_ctx) { pw_failed = true; return false; }
        pw_ready = true;
    }
    if (pw_conn) { p_pw_core_disconnect(pw_conn); pw_conn = NULL; }
    pw_core_broken = false;
    pw_conn = p_pw_context_connect(pw_ctx, NULL, 0);
    if (!pw_conn) { note("cannot connect to PipeWire: %s", strerror(errno)); return false; }
    pw_core_add_listener(pw_conn, &core_listener, &core_events, NULL);
    note("connected to PipeWire");
    return true;
}

/* ---------------------------------------------------------------- Aurora (Wayland) */
static struct wl_display* wl;
static struct wl_registry* registry;
static struct wl_shm* shm;
static struct ext_foreign_toplevel_list_v1* toplevel_list;
static struct ext_output_image_capture_source_manager_v1* output_sources;
static struct ext_foreign_toplevel_image_capture_source_manager_v1* window_sources;
static struct ext_image_copy_capture_manager_v1* copier;
/* desk3b: the active XKB keymap from Aurora's wl_keyboard (no focus ever comes here: only keymap + modifiers events) */
static struct wl_proxy* linux_dmabuf; extern const struct wl_interface zwp_linux_dmabuf_v1_interface;   /* desk3b: dma-buf capture targets (below) */
static struct wl_seat* wl_seat_; static struct wl_keyboard* wl_keyboard_;
static struct xkb_context* xkb_ctx; static struct xkb_keymap* xkb_map; static char* keymap_text; static size_t keymap_size; static uint32_t keymap_group;
/* libxkbcommon is loaded at run time (as libpipewire): without it keysyms use the US table */
#define XKB_FUNCS(X) X(xkb_context_new) X(xkb_keymap_new_from_buffer) X(xkb_keymap_unref) X(xkb_keymap_num_layouts) X(xkb_keymap_mod_get_index) \
    X(xkb_keymap_min_keycode) X(xkb_keymap_max_keycode) X(xkb_keymap_num_levels_for_key) X(xkb_keymap_key_get_syms_by_level) X(xkb_keymap_key_get_mods_for_level)
#define XKB_DECLARE(name) static __typeof__(name)* x_##name;
XKB_FUNCS(XKB_DECLARE)
static bool xkb_loaded, xkb_failed;
static bool xkb_load(void) {
    if (xkb_loaded || xkb_failed) return xkb_loaded;
    void* lib = dlopen("libxkbcommon.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!lib) { xkb_failed = true; return false; }
#define XKB_LOAD(name) if (!(x_##name = (__typeof__(name)*)dlsym(lib, #name))) { xkb_failed = true; return false; }
    XKB_FUNCS(XKB_LOAD)
    xkb_loaded = true; return true;
}
static void kb_keymap(void* d, struct wl_keyboard* k, uint32_t format, int32_t fd, uint32_t size) {
    (void)d; (void)k;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || size < 2 || size > 4 * 1024 * 1024) { close(fd); return; }
    char* text = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0); close(fd);
    if (text == MAP_FAILED) return;
    if (!xkb_load()) { munmap(text, size); return; }
    if (!xkb_ctx) xkb_ctx = x_xkb_context_new(XKB_CONTEXT_NO_DEFAULT_INCLUDES | XKB_CONTEXT_NO_ENVIRONMENT_NAMES);
    struct xkb_keymap* map = xkb_ctx ? x_xkb_keymap_new_from_buffer(xkb_ctx, text, strnlen(text, size), XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS) : NULL;
    char* copy = map ? malloc(size) : NULL;
    if (copy) { memcpy(copy, text, size); free(keymap_text); keymap_text = copy; keymap_size = size; if (xkb_map) x_xkb_keymap_unref(xkb_map); xkb_map = map; }
    else if (map) x_xkb_keymap_unref(map);
    munmap(text, size);
}
static void kb_enter(void* d, struct wl_keyboard* k, uint32_t serial, struct wl_surface* s, struct wl_array* keys) { (void)d; (void)k; (void)serial; (void)s; (void)keys; }
static void kb_leave(void* d, struct wl_keyboard* k, uint32_t serial, struct wl_surface* s) { (void)d; (void)k; (void)serial; (void)s; }
static void kb_key(void* d, struct wl_keyboard* k, uint32_t serial, uint32_t time, uint32_t key, uint32_t state) { (void)d; (void)k; (void)serial; (void)time; (void)key; (void)state; }
static void kb_modifiers(void* d, struct wl_keyboard* k, uint32_t serial, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t group) { (void)d; (void)k; (void)serial; (void)dep; (void)lat; (void)lock; keymap_group = group; }
static void kb_repeat(void* d, struct wl_keyboard* k, int32_t rate, int32_t delay) { (void)d; (void)k; (void)rate; (void)delay; }
static const struct wl_keyboard_listener keyboard_listener = {kb_keymap, kb_enter, kb_leave, kb_key, kb_modifiers, kb_repeat};
static void seat_caps(void* d, struct wl_seat* seat, uint32_t caps) {
    (void)d; if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !wl_keyboard_) { wl_keyboard_ = wl_seat_get_keyboard(seat); wl_keyboard_add_listener(wl_keyboard_, &keyboard_listener, NULL); }
}
static void seat_name(void* d, struct wl_seat* seat, const char* name) { (void)d; (void)seat; (void)name; }
static const struct wl_seat_listener seat_listener = {seat_caps, seat_name};
struct output { struct wl_output* o; uint32_t id; char name[64], description[128]; int w, h, x, y; };
static struct output outputs[MAX_OUTPUTS]; static int output_count;
struct window { struct ext_foreign_toplevel_handle_v1* h; char id[64], title[128], app_id[96]; bool done, closed; };
static struct window windows[MAX_WINDOWS]; static int window_count;
static void o_geometry(void* d, struct wl_output* o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sub, const char* make, const char* model, int32_t t) { (void)o; ((struct output*)d)->x = x; ((struct output*)d)->y = y; (void)pw; (void)ph; (void)sub; (void)make; (void)model; (void)t; }
static void o_mode(void* d, struct wl_output* o, uint32_t flags, int32_t w, int32_t h, int32_t r) { (void)o; (void)r; struct output* out = d; if (flags & WL_OUTPUT_MODE_CURRENT) { out->w = w; out->h = h; } }
static void o_done(void* d, struct wl_output* o) { (void)d; (void)o; }
static void o_scale(void* d, struct wl_output* o, int32_t s) { (void)d; (void)o; (void)s; }
static void o_name(void* d, struct wl_output* o, const char* name) { (void)o; snprintf(((struct output*)d)->name, 64, "%s", name); }
static void o_description(void* d, struct wl_output* o, const char* text) { (void)o; snprintf(((struct output*)d)->description, 128, "%s", text); }
static const struct wl_output_listener output_listener = {o_geometry, o_mode, o_done, o_scale, o_name, o_description};
static void h_closed(void* d, struct ext_foreign_toplevel_handle_v1* h) { (void)h; ((struct window*)d)->closed = true; }
static void h_done(void* d, struct ext_foreign_toplevel_handle_v1* h) { (void)h; ((struct window*)d)->done = true; }
static void h_title(void* d, struct ext_foreign_toplevel_handle_v1* h, const char* t) { (void)h; snprintf(((struct window*)d)->title, 128, "%s", t); }
static void h_app(void* d, struct ext_foreign_toplevel_handle_v1* h, const char* t) { (void)h; snprintf(((struct window*)d)->app_id, 96, "%s", t); }
static void h_identifier(void* d, struct ext_foreign_toplevel_handle_v1* h, const char* t) { (void)h; snprintf(((struct window*)d)->id, 64, "%s", t); }
static const struct ext_foreign_toplevel_handle_v1_listener handle_listener = {h_closed, h_done, h_title, h_app, h_identifier};
static void l_toplevel(void* d, struct ext_foreign_toplevel_list_v1* l, struct ext_foreign_toplevel_handle_v1* h) {
    (void)d; (void)l; int slot = -1;
    for (int i = 0; i < window_count && slot < 0; i++) if (windows[i].closed && windows[i].h) { ext_foreign_toplevel_handle_v1_destroy(windows[i].h); slot = i; }
    if (slot < 0 && window_count < MAX_WINDOWS) slot = window_count++;
    if (slot < 0) { ext_foreign_toplevel_handle_v1_destroy(h); return; }
    memset(&windows[slot], 0, sizeof(windows[slot])); windows[slot].h = h; ext_foreign_toplevel_handle_v1_add_listener(h, &handle_listener, &windows[slot]);
}
static void l_finished(void* d, struct ext_foreign_toplevel_list_v1* l) { (void)d; (void)l; }
static const struct ext_foreign_toplevel_list_v1_listener list_listener = {l_toplevel, l_finished};
static void global(void* d, struct wl_registry* r, uint32_t id, const char* name, uint32_t version) {
    (void)d;
    if (!strcmp(name, "wl_shm")) shm = wl_registry_bind(r, id, &wl_shm_interface, 1);
    else if (!strcmp(name, "wl_output") && version >= 4 && output_count < MAX_OUTPUTS) {
        struct output* o = &outputs[output_count++]; memset(o, 0, sizeof(*o)); o->id = id;
        o->o = wl_registry_bind(r, id, &wl_output_interface, 4); wl_output_add_listener(o->o, &output_listener, o);
    }
    else if (!strcmp(name, "ext_foreign_toplevel_list_v1")) { toplevel_list = wl_registry_bind(r, id, &ext_foreign_toplevel_list_v1_interface, 1); ext_foreign_toplevel_list_v1_add_listener(toplevel_list, &list_listener, NULL); }
    else if (!strcmp(name, "ext_output_image_capture_source_manager_v1")) output_sources = wl_registry_bind(r, id, &ext_output_image_capture_source_manager_v1_interface, 1);
    else if (!strcmp(name, "ext_foreign_toplevel_image_capture_source_manager_v1")) window_sources = wl_registry_bind(r, id, &ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1);
    else if (!strcmp(name, "ext_image_copy_capture_manager_v1")) copier = wl_registry_bind(r, id, &ext_image_copy_capture_manager_v1_interface, 1);
    else if (!strcmp(name, "zwp_linux_dmabuf_v1") && version >= 3 && !linux_dmabuf) linux_dmabuf = wl_registry_bind(r, id, &zwp_linux_dmabuf_v1_interface, 3);   /* desk3b */
    else if (!strcmp(name, "wl_seat") && !wl_seat_) { wl_seat_ = wl_registry_bind(r, id, &wl_seat_interface, version < 5 ? version : 5); wl_seat_add_listener(wl_seat_, &seat_listener, NULL); }
}
static void global_remove(void* d, struct wl_registry* r, uint32_t id) {
    (void)d; (void)r;
    for (int i = 0; i < output_count; i++) if (outputs[i].id == id) { wl_output_destroy(outputs[i].o); outputs[i] = outputs[--output_count]; if (i < output_count) wl_output_add_listener(outputs[i].o, &output_listener, &outputs[i]); break; }
}
static const struct wl_registry_listener registry_listener = {global, global_remove};
static bool aurora_up(void) {
    if (wl) { if (wl_display_get_error(wl)) { note("lost the Aurora connection"); return false; } return true; }
    wl = wl_display_connect(NULL);
    if (!wl) { note("cannot reach Aurora: %s", strerror(errno)); return false; }
    registry = wl_display_get_registry(wl); wl_registry_add_listener(registry, &registry_listener, NULL);
    if (wl_display_roundtrip(wl) < 0 || wl_display_roundtrip(wl) < 0) { note("Aurora connection failed"); return false; }
    if (!shm || !copier || !output_sources || !window_sources || !toplevel_list) {
        note("Aurora offers no screen capture to this program (shm=%d copy=%d)", shm != NULL, copier != NULL);
        return false;
    }
    note("Aurora capture ready: %d displays, %d windows", output_count, window_count);
    return true;
}

/* ---------------------------------------------------------------- sessions and streams */
struct pwbuf { struct pw_buffer* b; int fd; void* map; size_t size; struct wl_buffer* wl; bool dmabuf; uint32_t handle; };   /* desk3b: a virtio-gpu dma-buf */
struct stream;
struct cast_session {
    bool used, selected, started, closing; char path[256], app[256];
    uint32_t types, cursor; bool multiple;
    DBusMessage* start_call; char request[256]; bool request_registered; uint64_t start_deadline;
    pid_t picker; int pipe; char out[4096]; size_t out_used;
    struct stream* streams[MAX_STREAMS]; int nstreams;
    uint32_t persist; char restore[1024], choice[4096];   /* persist_mode / restore_data (ScreenCast v4+, desk3 round 2) */
    /* RemoteDesktop (desk3 round 2): devices asked for / granted, the frontend that created the session, the uinput device */
    bool remote; uint32_t devices, granted; char creator[96]; int uinput; double rx, ry, wheel_x, wheel_y; int auto_shift;
    uint8_t down[(KEY_MAX + 1) / 8];
    /* desk3b: the touchscreen device, its slots (-1 free) and tracking ids; the keysym modifiers added; the EIS server */
    int touch; int32_t slot_id[10]; int32_t eis_touch[10]; int next_tracking, touches; unsigned auto_mods;
    struct eis* eis; bool eis_dirty_pointer, eis_dirty_touch; double eis_rx, eis_ry, eis_wheel;
    struct eis_device *d_rel, *d_abs, *d_kbd, *d_touch;
};
struct stream {
    struct cast_session* owner; uint32_t kind; char key[64], label[192];
    struct ext_image_copy_capture_session_v1* session; int w, h; bool constraints, stopped, shm_xrgb, shm_argb, dmabuf_ok, use_dmabuf;
    struct ext_image_copy_capture_frame_v1* frame; struct pw_buffer* frame_buf; struct pw_buffer* held;
    struct pw_stream* pw; struct spa_hook listener; uint32_t node; enum pw_stream_state state; bool streaming;
    uint32_t format; int fps_num, fps_den; bool negotiated; int nw, nh;   /* nw/nh: the size the stream was offered */
    uint64_t due, seq, frames;
    uint64_t t0_ns, t0_busy, t0_self_us, t0_frames;   /* desk3b: CPU per frame, from the first frame on */
};
static DBusConnection* bus;
static struct cast_session sessions[MAX_SESSIONS];

static void stream_free(struct stream* s);
static void session_closed(struct cast_session* c, bool signal_closed);
static void start_reply(struct cast_session* c, uint32_t code);

/* the frontend's wire format: (u response, a{sv} results) */
static void reply_empty(DBusMessage* call, uint32_t code) {
    DBusMessage* r = dbus_message_new_method_return(call); if (!r) return;
    DBusMessageIter it, dict; dbus_message_iter_init_append(r, &it); dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &code);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict); dbus_message_iter_close_container(&it, &dict);
    dbus_connection_send(bus, r, NULL); dbus_message_unref(r);
}
static DBusHandlerResult fail(DBusMessage* m, const char* text) {
    DBusMessage* r = dbus_message_new_error(m, "org.freedesktop.DBus.Error.InvalidArgs", text); if (r) { dbus_connection_send(bus, r, NULL); dbus_message_unref(r); }
    return DBUS_HANDLER_RESULT_HANDLED;
}
static struct cast_session* session_at(const char* path) { for (int i = 0; i < MAX_SESSIONS; i++) if (sessions[i].used && !strcmp(sessions[i].path, path)) return &sessions[i]; return NULL; }
static bool option(DBusMessageIter* options, const char* name, DBusMessageIter* value) {
    DBusMessageIter dict, entry; if (dbus_message_iter_get_arg_type(options) != DBUS_TYPE_ARRAY) return false; dbus_message_iter_recurse(options, &dict);
    while (dbus_message_iter_get_arg_type(&dict) == DBUS_TYPE_DICT_ENTRY) {
        dbus_message_iter_recurse(&dict, &entry); const char* key; dbus_message_iter_get_basic(&entry, &key); dbus_message_iter_next(&entry);
        if (!strcmp(key, name) && dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT) { dbus_message_iter_recurse(&entry, value); return true; }
        dbus_message_iter_next(&dict);
    }
    return false;
}
static bool option_u32(DBusMessageIter* options, const char* name, uint32_t* out) {
    DBusMessageIter v; if (!option(options, name, &v) || dbus_message_iter_get_arg_type(&v) != DBUS_TYPE_UINT32) return false;
    dbus_uint32_t x; dbus_message_iter_get_basic(&v, &x); *out = x; return true;
}
static bool option_bool(DBusMessageIter* options, const char* name) {
    DBusMessageIter v; dbus_bool_t b = 0; if (option(options, name, &v) && dbus_message_iter_get_arg_type(&v) == DBUS_TYPE_BOOLEAN) dbus_message_iter_get_basic(&v, &b); return b;
}

/* ---- desk3b: dma-buf buffers for the GPU path (--gpu, virgl). The backend allocates virtio-gpu resources on the render
 * node (DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, linear B8G8R8X8), exports them as dma-bufs (PRIME), hands each to Aurora as a
 * zwp_linux_dmabuf_v1 wl_buffer (the capture target: Aurora writes it and uploads the changed box to the host resource)
 * and to PipeWire as SPA_DATA_DmaBuf with the LINEAR modifier, which the consumer imports into its GPU (EGL) instead of
 * uploading a shared-memory frame. Offered first when Aurora advertises dma-buf targets; memfd stays the fallback (the
 * second format, for consumers without dma-buf import). NEXUS_SCREENCAST_DMABUF=0 turns it off (measurements). ---- */
extern const struct wl_interface zwp_linux_buffer_params_v1_interface;
static const struct wl_interface* lindmabuf_types[] = {NULL, NULL, NULL, NULL, NULL, NULL, &zwp_linux_buffer_params_v1_interface, &wl_buffer_interface, NULL, NULL, NULL, NULL, &wl_buffer_interface};
static const struct wl_message lindmabuf_requests[] = {{"destroy", "", lindmabuf_types + 0}, {"create_params", "n", lindmabuf_types + 6}};
static const struct wl_message lindmabuf_events[] = {{"format", "u", lindmabuf_types + 0}, {"modifier", "3uuu", lindmabuf_types + 0}};
const struct wl_interface zwp_linux_dmabuf_v1_interface = {"zwp_linux_dmabuf_v1", 3, 2, lindmabuf_requests, 2, lindmabuf_events};
static const struct wl_message linparams_requests[] = {{"destroy", "", lindmabuf_types + 0}, {"add", "huuuuu", lindmabuf_types + 0}, {"create", "iiuu", lindmabuf_types + 0}, {"create_immed", "2niiuu", lindmabuf_types + 7}};
static const struct wl_message linparams_events[] = {{"created", "n", lindmabuf_types + 12}, {"failed", "", lindmabuf_types + 0}};
const struct wl_interface zwp_linux_buffer_params_v1_interface = {"zwp_linux_buffer_params_v1", 3, 4, linparams_requests, 2, linparams_events};
static int render_fd = -2;              /* -2: not opened yet, -1: none */
static bool dmabuf_wanted(void) {
    const char* off = getenv("NEXUS_SCREENCAST_DMABUF"); if (off && !strcmp(off, "0")) return false;
    if (render_fd == -2) render_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    return render_fd >= 0 && linux_dmabuf;
}
struct virtgpu_create { uint32_t target, format, bind, width, height, depth, array_size, last_level, nr_samples, flags, bo_handle, res_handle, size, stride; };
struct drm_prime { uint32_t handle, flags; int32_t fd; };
#define VIRTGPU_IOWR(nr, size) (0xC0000000U | ((uint32_t)(size) << 16) | ('d' << 8) | (nr))
static int drm_ioctl(unsigned long request, void* argument) { int r; do r = ioctl(render_fd, request, argument); while (r == -1 && (errno == EINTR || errno == EAGAIN)); return r; }
/* a linear BGRX (or BGRA) resource w x h: its dma-buf (or -1); handle out */
static int dmabuf_alloc(int w, int h, uint32_t* handle, bool alpha) {
    struct virtgpu_create c; memset(&c, 0, sizeof(c));
    c.target = 2; c.format = alpha ? 1 : 2;   /* PIPE_TEXTURE_2D, VIRGL_FORMAT_B8G8R8A8_UNORM / B8G8R8X8_UNORM */
    c.bind = (1u << 1) | (1u << 3) | (1u << 20);   /* render target, sampler view, shared */
    c.width = (uint32_t)w; c.height = (uint32_t)h; c.depth = 1; c.array_size = 1; c.size = (uint32_t)w * 4u * (uint32_t)h; c.stride = (uint32_t)w * 4u;
    if (drm_ioctl(VIRTGPU_IOWR(0x44, sizeof(c)), &c)) return -1;
    struct drm_prime prime = {c.bo_handle, O_CLOEXEC | O_RDWR, -1};
    if (drm_ioctl(VIRTGPU_IOWR(0x2D, sizeof(prime)), &prime) || prime.fd < 0) { struct { uint32_t handle, pad; } close_request = {c.bo_handle, 0}; drm_ioctl(0x40086409, &close_request); return -1; }
    *handle = c.bo_handle; return prime.fd;
}
static void dmabuf_free(int fd, uint32_t handle) {
    if (fd >= 0) close(fd);
    if (handle) { struct { uint32_t handle, pad; } close_request = {handle, 0}; drm_ioctl(0x40086409, &close_request); }   /* DRM_IOCTL_GEM_CLOSE */
}
static struct wl_buffer* dmabuf_wl_buffer(int fd, int w, int h, uint32_t format) {   /* zwp_linux_dmabuf_v1: params.add + create_immed */
    struct wl_proxy* params = wl_proxy_marshal_flags(linux_dmabuf, 1, &zwp_linux_buffer_params_v1_interface, wl_proxy_get_version(linux_dmabuf), 0, NULL);
    if (!params) return NULL;
    wl_proxy_marshal_flags(params, 1, NULL, wl_proxy_get_version(params), 0, fd, 0u, 0u, (uint32_t)w * 4u, 0u, 0u);   /* plane 0, LINEAR */
    struct wl_proxy* buffer = wl_proxy_marshal_flags(params, 3, &wl_buffer_interface, wl_proxy_get_version(params), 0, NULL, w, h, format, 0u);
    wl_proxy_marshal_flags(params, 0, NULL, wl_proxy_get_version(params), WL_MARSHAL_FLAG_DESTROY);
    return (struct wl_buffer*)buffer;
}

/* ---- the PipeWire side of a stream ---- */
#define MOD_IMPLICIT 0x00ffffffffffffffLL   /* DRM_FORMAT_MOD_INVALID: the driver's own layout (linear for these resources) */
static const struct spa_pod* format_dmabuf(struct spa_pod_builder* b, int w, int h, bool fixate, int64_t chosen, uint32_t format) {   /* BGRx/BGRA + LINEAR/implicit (desk3b) */
    struct spa_rectangle size = SPA_RECTANGLE((uint32_t)w, (uint32_t)h);
    struct spa_fraction zero = SPA_FRACTION(0, 1), def = SPA_FRACTION(30, 1), min = SPA_FRACTION(1, 1), max = SPA_FRACTION(60, 1);
    struct spa_pod_frame f, c;
    spa_pod_builder_push_object(b, &f, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
                        0);
    if (fixate) spa_pod_builder_add(b, SPA_FORMAT_VIDEO_format, SPA_POD_Id(format), 0);
    else spa_pod_builder_add(b, SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(3, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA), 0);
    if (fixate) { spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY); spa_pod_builder_long(b, chosen); }
    else {   /* LINEAR (default) or the implicit modifier */
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE);
        spa_pod_builder_push_choice(b, &c, SPA_CHOICE_Enum, 0); spa_pod_builder_long(b, 0); spa_pod_builder_long(b, 0); spa_pod_builder_long(b, MOD_IMPLICIT); spa_pod_builder_pop(b, &c);
    }
    spa_pod_builder_add(b, SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&size), SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&zero),
                        SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_CHOICE_RANGE_Fraction(&def, &min, &max), 0);
    return spa_pod_builder_pop(b, &f);
}
/* the formats a stream offers: dma-buf first when possible, shared memory always */
static int stream_formats(struct stream* s, struct spa_pod_builder* b, const struct spa_pod** params, int w, int h);
static const struct spa_pod* format_param(struct spa_pod_builder* b, int w, int h) {
    struct spa_rectangle size = SPA_RECTANGLE((uint32_t)w, (uint32_t)h);
    struct spa_fraction zero = SPA_FRACTION(0, 1), def = SPA_FRACTION(30, 1), min = SPA_FRACTION(1, 1), max = SPA_FRACTION(60, 1);
    return spa_pod_builder_add_object(b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(3, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA),
        SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&size), SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&zero),
        SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_CHOICE_RANGE_Fraction(&def, &min, &max));
}
static void on_state(void* data, enum pw_stream_state old, enum pw_stream_state state, const char* error) {
    struct stream* s = data; (void)old; s->state = state;
    note("stream %s: %s%s%s", s->key, p_pw_stream_state_as_string(state), error ? " " : "", error ? error : "");
    if (!s->node && state >= PW_STREAM_STATE_PAUSED) s->node = p_pw_stream_get_node_id(s->pw);
    s->streaming = state == PW_STREAM_STATE_STREAMING;
    if (state == PW_STREAM_STATE_ERROR && s->owner) session_closed(s->owner, true);
}
static int stream_formats(struct stream* s, struct spa_pod_builder* b, const struct spa_pod** params, int w, int h) {
    int n = 0;
    if (s->dmabuf_ok && dmabuf_wanted()) params[n++] = format_dmabuf(b, w, h, false, 0, SPA_VIDEO_FORMAT_BGRx);
    params[n++] = format_param(b, w, h);
    return n;
}
static void on_param(void* data, uint32_t id, const struct spa_pod* param) {
    struct stream* s = data; if (id != SPA_PARAM_Format || !param) return;
    struct spa_video_info_raw info; memset(&info, 0, sizeof(info));
    if (spa_format_video_raw_parse(param, &info) < 0) { note("stream %s: unusable format", s->key); return; }
    const struct spa_pod_prop* modifier = spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_modifier);
    s->use_dmabuf = modifier && s->dmabuf_ok && dmabuf_wanted();   /* desk3b: the consumer took the dma-buf format */
    int64_t chosen = 0; bool linear = false, implicit = false;   /* the modifier(s) left: LINEAR preferred, else the implicit one */
    if (modifier) {
        uint32_t count = 0, choice = 0; const struct spa_pod* values = spa_pod_get_values(&modifier->value, &count, &choice);
        if (values && SPA_POD_TYPE(values) == SPA_TYPE_Long) {
            const int64_t* v = SPA_POD_BODY_CONST(values);
            for (uint32_t i = choice == SPA_CHOICE_None ? 0 : (count > 1 ? 1 : 0); i < count; i++) { if (v[i] == 0) linear = true; if (v[i] == MOD_IMPLICIT) implicit = true; }
            if (choice == SPA_CHOICE_None && count >= 1) { linear = v[0] == 0; implicit = v[0] == MOD_IMPLICIT; }
        }
        chosen = linear ? 0 : implicit ? MOD_IMPLICIT : 0;
        if (s->use_dmabuf && !linear && !implicit) s->use_dmabuf = false;   /* a layout we cannot produce */
    }
    s->format = info.format; s->fps_num = info.max_framerate.num ? (int)info.max_framerate.num : 30; s->fps_den = info.max_framerate.denom ? (int)info.max_framerate.denom : 1;
    if (s->fps_num > 60 * s->fps_den) { s->fps_num = 60; s->fps_den = 1; }
    s->negotiated = true;
    int stride = s->nw * 4, size = stride * s->nh;
    uint8_t buffer[1024]; struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer)); const struct spa_pod* params[3]; int n = 0;
    if (s->use_dmabuf && (modifier->flags & SPA_POD_PROP_FLAG_DONT_FIXATE)) params[n++] = format_dmabuf(&b, s->nw, s->nh, true, chosen, info.format);   /* we fixate */
    params[n++] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8), SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
        SPA_PARAM_BUFFERS_size, SPA_POD_Int(size), SPA_PARAM_BUFFERS_stride, SPA_POD_Int(stride),
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(s->use_dmabuf ? 1 << SPA_DATA_DmaBuf : 1 << SPA_DATA_MemFd));
    params[n++] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
        SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header), SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)));
    p_pw_stream_update_params(s->pw, params, (uint32_t)n);
    note("stream %s: %s %dx%d up to %d/%d frames/s buffers=%s modifier=%s", s->key, s->format == SPA_VIDEO_FORMAT_BGRA ? "BGRA" : "BGRx", s->nw, s->nh, s->fps_num, s->fps_den,
         s->use_dmabuf ? "dmabuf" : "memfd", !modifier ? "none" : linear ? "linear" : implicit ? "implicit" : "other");
}
static void on_add_buffer(void* data, struct pw_buffer* b) {
    struct stream* s = data; struct spa_data* d = &b->buffer->datas[0];
    if (s->use_dmabuf && (d->type & (1u << SPA_DATA_DmaBuf))) {   /* desk3b: a virtio-gpu dma-buf */
        struct pwbuf* pb = calloc(1, sizeof(*pb)); if (!pb) return;
        int stride = s->nw * 4; pb->size = (size_t)stride * (size_t)s->nh; pb->b = b; pb->dmabuf = true;
        bool alpha = s->format == SPA_VIDEO_FORMAT_BGRA; pb->fd = dmabuf_alloc(s->nw, s->nh, &pb->handle, alpha);
        if (pb->fd < 0) { note("stream %s: dma-buf allocation failed: %s", s->key, strerror(errno)); free(pb); return; }
        pb->wl = dmabuf_wl_buffer(pb->fd, s->nw, s->nh, alpha ? 0x34325241u : 0x34325258u);   /* ARGB8888 / XRGB8888 */
        if (!pb->wl) { dmabuf_free(pb->fd, pb->handle); free(pb); return; }
        d->type = SPA_DATA_DmaBuf; d->flags = SPA_DATA_FLAG_READABLE; d->fd = pb->fd; d->mapoffset = 0; d->maxsize = (uint32_t)pb->size; d->data = NULL;
        d->chunk->offset = 0; d->chunk->size = 0; d->chunk->stride = stride;
        b->user_data = pb; return;
    }
    if (!(d->type & (1u << SPA_DATA_MemFd))) { note("stream %s: consumer offers no shared-memory buffers", s->key); return; }
    struct pwbuf* pb = calloc(1, sizeof(*pb)); if (!pb) return;   /* shared memory: the capture's wl_shm buffer itself */
    int stride = s->nw * 4; pb->size = (size_t)stride * (size_t)s->nh; pb->b = b;
    pb->fd = memfd_create("aurora-screencast", MFD_CLOEXEC);
    if (pb->fd < 0 || ftruncate(pb->fd, (off_t)pb->size)) { if (pb->fd >= 0) close(pb->fd); free(pb); return; }
    pb->map = mmap(NULL, pb->size, PROT_READ | PROT_WRITE, MAP_SHARED, pb->fd, 0);
    if (pb->map == MAP_FAILED) { close(pb->fd); free(pb); return; }
    struct wl_shm_pool* pool = wl_shm_create_pool(shm, pb->fd, (int32_t)pb->size);
    pb->wl = wl_shm_pool_create_buffer(pool, 0, s->nw, s->nh, stride, s->format == SPA_VIDEO_FORMAT_BGRA ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    d->type = SPA_DATA_MemFd; d->flags = SPA_DATA_FLAG_READABLE; d->fd = pb->fd; d->mapoffset = 0; d->maxsize = (uint32_t)pb->size; d->data = pb->map;
    d->chunk->offset = 0; d->chunk->size = 0; d->chunk->stride = stride;
    b->user_data = pb;
}
static void on_remove_buffer(void* data, struct pw_buffer* b) {
    struct stream* s = data; struct pwbuf* pb = b->user_data; if (!pb) return;
    if (s->frame_buf == b && s->frame) { ext_image_copy_capture_frame_v1_destroy(s->frame); s->frame = NULL; s->frame_buf = NULL; }
    if (s->held == b) s->held = NULL;
    if (pb->wl) wl_buffer_destroy(pb->wl);
    if (pb->dmabuf) dmabuf_free(pb->fd, pb->handle); else { munmap(pb->map, pb->size); close(pb->fd); }
    free(pb); b->user_data = NULL;
}
static const struct pw_stream_events stream_events = {PW_VERSION_STREAM_EVENTS, .state_changed = on_state, .param_changed = on_param,
    .add_buffer = on_add_buffer, .remove_buffer = on_remove_buffer};
static bool stream_publish(struct stream* s) {
    if (s->pw) return true;
    s->nw = s->w; s->nh = s->h;
    struct pw_properties* props = p_pw_properties_new(PW_KEY_MEDIA_CLASS, "Video/Source", PW_KEY_NODE_NAME, "aurora-screencast",
        PW_KEY_NODE_DESCRIPTION, s->label, PW_KEY_MEDIA_ROLE, "Screen", NULL);
    s->pw = p_pw_stream_new(pw_conn, "aurora-screencast", props);
    if (!s->pw) { note("stream %s: pw_stream_new failed", s->key); return false; }
    p_pw_stream_add_listener(s->pw, &s->listener, &stream_events, s);
    uint8_t buffer[2048]; struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer)); const struct spa_pod* params[2]; int n = stream_formats(s, &b, params, s->w, s->h);
    if (p_pw_stream_connect(s->pw, PW_DIRECTION_OUTPUT, PW_ID_ANY, PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_ALLOC_BUFFERS, params, (uint32_t)n) < 0) {
        note("stream %s: pw_stream_connect failed", s->key); return false; }
    return true;
}

/* ---- the Aurora side of a stream ---- */
static void cs_size(void* d, struct ext_image_copy_capture_session_v1* x, uint32_t w, uint32_t h) { (void)x; struct stream* s = d; s->w = (int)w; s->h = (int)h; }
static void cs_shm(void* d, struct ext_image_copy_capture_session_v1* x, uint32_t f) { (void)x; struct stream* s = d; if (f == WL_SHM_FORMAT_XRGB8888) s->shm_xrgb = true; if (f == WL_SHM_FORMAT_ARGB8888) s->shm_argb = true; }
static void cs_dev(void* d, struct ext_image_copy_capture_session_v1* x, struct wl_array* a) { (void)d; (void)x; (void)a; }
static void cs_dmabuf(void* d, struct ext_image_copy_capture_session_v1* x, uint32_t f, struct wl_array* m) {   /* desk3b: XRGB8888 with LINEAR */
    (void)x; struct stream* s = d; uint64_t* mod; if (f != 0x34325258u) return;
    wl_array_for_each(mod, m) if (*mod == 0) s->dmabuf_ok = true;
}
static void cs_done(void* d, struct ext_image_copy_capture_session_v1* x) {
    (void)x; struct stream* s = d; bool first = !s->constraints; s->constraints = true;
    if (!first && s->pw && (s->w != s->nw || s->h != s->nh)) {   /* a window was resized: offer the new size */
        s->nw = s->w; s->nh = s->h; s->negotiated = false;
        uint8_t buffer[2048]; struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer)); const struct spa_pod* params[2]; int n = stream_formats(s, &b, params, s->w, s->h);
        p_pw_stream_update_params(s->pw, params, (uint32_t)n); note("stream %s: new size %dx%d", s->key, s->w, s->h);
    }
}
static void cs_stopped(void* d, struct ext_image_copy_capture_session_v1* x) {
    (void)x; struct stream* s = d; s->stopped = true; note("stream %s: Aurora stopped the capture", s->key);
}
static const struct ext_image_copy_capture_session_v1_listener cs_listener = {cs_size, cs_shm, cs_dev, cs_dmabuf, cs_done, cs_stopped};
static void fr_transform(void* d, struct ext_image_copy_capture_frame_v1* f, uint32_t t) { (void)d; (void)f; (void)t; }
static void fr_damage(void* d, struct ext_image_copy_capture_frame_v1* f, int32_t x, int32_t y, int32_t w, int32_t h) { (void)d; (void)f; (void)x; (void)y; (void)w; (void)h; }
static void fr_time(void* d, struct ext_image_copy_capture_frame_v1* f, uint32_t hi, uint32_t lo, uint32_t ns) { (void)d; (void)f; (void)hi; (void)lo; (void)ns; }
static void fr_ready(void* d, struct ext_image_copy_capture_frame_v1* f) {
    struct stream* s = d; struct pw_buffer* b = s->frame_buf;
    ext_image_copy_capture_frame_v1_destroy(f); s->frame = NULL; s->frame_buf = NULL;
    if (!b || !b->user_data) return;
    struct spa_buffer* sb = b->buffer; struct spa_data* data = &sb->datas[0];
    data->chunk->offset = 0; data->chunk->stride = s->nw * 4; data->chunk->size = (uint32_t)(s->nw * 4 * s->nh); data->chunk->flags = 0;
    struct spa_meta_header* h = spa_buffer_find_meta_data(sb, SPA_META_Header, sizeof(*h));
    if (h) { h->pts = (int64_t)now_ns(); h->flags = 0; h->seq = s->seq++; h->dts_offset = 0; }
    p_pw_stream_queue_buffer(s->pw, b);
    uint64_t now = now_ns(); s->due = now + 1000000000ull * (uint64_t)s->fps_den / (uint64_t)(s->fps_num > 0 ? s->fps_num : 30);
    if (++s->frames == 1 || s->frames % 300 == 0) note("stream %s: %llu frames", s->key, (unsigned long long)s->frames);
    if (s->frames == 1) { s->t0_ns = now_ns(); s->t0_busy = system_busy_ms(); s->t0_self_us = self_cpu_us(); s->t0_frames = 1; }
}
static void fr_failed(void* d, struct ext_image_copy_capture_frame_v1* f, uint32_t reason) {
    struct stream* s = d; ext_image_copy_capture_frame_v1_destroy(f); s->frame = NULL;
    s->held = s->frame_buf; s->frame_buf = NULL;   /* kept for the next try (or given back when the stream ends) */
    if (reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED) s->stopped = true;
}
static const struct ext_image_copy_capture_frame_v1_listener fr_listener = {fr_transform, fr_damage, fr_time, fr_ready, fr_failed};

static void stream_free(struct stream* s) {
    if (!s) return;
    if (s->frames > s->t0_frames + 10) {
        uint64_t n = s->frames - s->t0_frames, busy = system_busy_ms() - s->t0_busy, self = self_cpu_us() - s->t0_self_us;
        double seconds = (double)(now_ns() - s->t0_ns) / 1e9;
        note("stream %s: end frames=%llu fps=%.1f buffers=%s system_cpu_ms_per_frame=%.2f backend_cpu_ms_per_frame=%.3f", s->key, (unsigned long long)n,
             seconds > 0 ? (double)n / seconds : 0.0, s->use_dmabuf ? "dmabuf" : "memfd", (double)busy / (double)n, (double)self / 1000.0 / (double)n);
    }
    if (s->frame) { ext_image_copy_capture_frame_v1_destroy(s->frame); s->frame = NULL; }
    if (s->pw) { p_pw_stream_destroy(s->pw); s->pw = NULL; }   /* removes (frees) its buffers first */
    if (s->session) ext_image_copy_capture_session_v1_destroy(s->session);
    free(s);
}
/* A source for the chosen key: "output NAME" or "window IDENTIFIER". */
static struct stream* stream_new(struct cast_session* c, const char* line) {
    char kind[16], key[64]; if (sscanf(line, "%15s %63s", kind, key) != 2) return NULL;
    struct ext_image_capture_source_v1* source = NULL; struct stream* s = calloc(1, sizeof(*s)); if (!s) return NULL;
    s->owner = c; snprintf(s->key, sizeof(s->key), "%s", key);
    if (!strcmp(kind, "output") && (c->types & SOURCE_MONITOR)) {
        for (int i = 0; i < output_count && !source; i++) if (!strcmp(outputs[i].name, key)) {
            source = ext_output_image_capture_source_manager_v1_create_source(output_sources, outputs[i].o);
            snprintf(s->label, sizeof(s->label), "Screen %s", outputs[i].description[0] ? outputs[i].description : key); }
        s->kind = SOURCE_MONITOR;
    } else if (!strcmp(kind, "window") && (c->types & SOURCE_WINDOW)) {
        for (int i = 0; i < window_count && !source; i++) if (windows[i].h && !windows[i].closed && !strcmp(windows[i].id, key)) {
            source = ext_foreign_toplevel_image_capture_source_manager_v1_create_source(window_sources, windows[i].h);
            snprintf(s->label, sizeof(s->label), "Window %s", windows[i].title[0] ? windows[i].title : windows[i].app_id); }
        s->kind = SOURCE_WINDOW;
    }
    if (!source) { free(s); return NULL; }
    s->session = ext_image_copy_capture_manager_v1_create_session(copier, source, c->cursor == CURSOR_EMBEDDED ? EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS : 0);
    ext_image_capture_source_v1_destroy(source);   /* the session keeps what it needs */
    ext_image_copy_capture_session_v1_add_listener(s->session, &cs_listener, s);
    return s;
}

/* ---- RemoteDesktop input (desk3 round 2): one uinput device per started session, on a descriptor from Aurora. The
 * kernel feeds its keys and pointer into the console nodes Aurora reads, so injected input takes the path of
 * real input (shortcuts, the lock screen, focus). Absolute positions use the console pointer's 0..32767 range, which
 * Aurora maps onto its first display; positions on another display go there by absolute (0,0) + relative motion. ---- */
#define DEVICE_KEYBOARD 1u
#define DEVICE_POINTER 2u
#define DEVICE_TOUCHSCREEN 4u   /* desk3b */
static void ev(struct input_event* e, unsigned type, unsigned code, int value) { memset(e, 0, sizeof(*e)); e->type = (uint16_t)type; e->code = (uint16_t)code; e->value = value; }
static void rd_write(struct cast_session* c, const struct input_event* events, int n) {
    if (c->uinput < 0 || n <= 0) return;
    for (int i = 0; i < n; i++) if (events[i].type == EV_KEY && events[i].code <= KEY_MAX) {
        unsigned k = events[i].code; if (events[i].value) c->down[k / 8] |= (uint8_t)(1u << (k % 8)); else c->down[k / 8] &= (uint8_t)~(1u << (k % 8)); }
    size_t want = (size_t)n * sizeof(*events); if (write(c->uinput, events, want) != (ssize_t)want) note("RemoteDesktop %s: uinput write: %s", c->path, strerror(errno));
}
static void rd_emit(struct cast_session* c, unsigned type, unsigned code, int value) {   /* one event and SYN_REPORT */
    struct input_event e[2]; ev(&e[0], type, code, value); ev(&e[1], EV_SYN, SYN_REPORT, 0); rd_write(c, e, 2);
}
static bool rd_pressed(const struct cast_session* c, unsigned k) { return k <= KEY_MAX && (c->down[k / 8] & (1u << (k % 8))); }
/* /dev/uinput as Aurora opens it for this backend, over a socket pair (aurora_remote.h): a program that opens the node
 * itself gets game controllers only. Aurora closes its end when it refuses. */
static int rd_device(void) {
    const char* run = getenv("XDG_RUNTIME_DIR"); int pair[2], fd = -1; if (!run || strlen(run) > 80) { errno = ENOENT; return -1; }
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair)) return -1;
    struct sockaddr_un a = {.sun_family = AF_UNIX}; snprintf(a.sun_path, sizeof(a.sun_path), "%s/aurora-control", run);
    char text[] = "remote-input\n", control[CMSG_SPACE(sizeof(int))]; memset(control, 0, sizeof(control)); struct iovec iov = {text, sizeof(text) - 1};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
    struct cmsghdr* c = CMSG_FIRSTHDR(&m); c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int)); memcpy(CMSG_DATA(c), &pair[1], sizeof(int));
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); struct timeval tv = {3, 0}; setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    bool sent = s >= 0 && !connect(s, (struct sockaddr*)&a, sizeof(a)) && sendmsg(s, &m, MSG_NOSIGNAL) == (ssize_t)iov.iov_len; int error = errno;
    close(pair[1]); iov = (struct iovec){text, 1}; m.msg_controllen = sizeof(control);
    if (sent) { ssize_t n = recvmsg(pair[0], &m, MSG_CMSG_CLOEXEC); error = n < 0 ? errno : EACCES; c = n > 0 ? CMSG_FIRSTHDR(&m) : NULL; if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) memcpy(&fd, CMSG_DATA(c), sizeof(int)); }
    if (s >= 0) close(s); close(pair[0]); errno = error; return fd;
}
/* desk3b: the touchscreen (INPUT_PROP_DIRECT, protocol B over the whole desktop: Aurora maps a device named "Aurora remote
 * desktop touch" onto the bounding box of its displays, aurora_touch.c), and the stop channel: Aurora's menu-bar indicator
 * writes LED_MISC into a remote device's evdev node (aurora_remote.c), uinput hands it to us, the session ends. */
static int rd_open_touch(struct cast_session* c) {
    int fd = rd_device();
    if (fd < 0) { note("RemoteDesktop: /dev/uinput: %s", strerror(errno)); return -1; }
    bool ok = !ioctl(fd, UI_SET_EVBIT, EV_KEY) && !ioctl(fd, UI_SET_EVBIT, EV_ABS) && !ioctl(fd, UI_SET_EVBIT, EV_SYN) && !ioctl(fd, UI_SET_EVBIT, EV_LED) &&
              !ioctl(fd, UI_SET_LEDBIT, LED_MISC) && !ioctl(fd, UI_SET_KEYBIT, BTN_TOUCH) && !ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_DIRECT);
    static const struct { int code, max; } axes[] = {{ABS_X, 32767}, {ABS_Y, 32767}, {ABS_MT_SLOT, 9}, {ABS_MT_TRACKING_ID, 65535}, {ABS_MT_POSITION_X, 32767}, {ABS_MT_POSITION_Y, 32767}};
    for (unsigned i = 0; ok && i < sizeof(axes) / sizeof(*axes); i++) { struct uinput_abs_setup a; memset(&a, 0, sizeof(a)); a.code = (uint16_t)axes[i].code; a.absinfo.maximum = axes[i].max; ok = !ioctl(fd, UI_ABS_SETUP, &a); }
    struct uinput_setup s; memset(&s, 0, sizeof(s)); s.id.bustype = BUS_VIRTUAL; s.id.vendor = 0x4e58; s.id.product = 0x5254; s.id.version = 1;
    snprintf(s.name, sizeof(s.name), "Aurora remote desktop touch");
    ok = ok && !ioctl(fd, UI_DEV_SETUP, &s) && !ioctl(fd, UI_DEV_CREATE);
    if (!ok) { note("RemoteDesktop: touch device setup failed: %s", strerror(errno)); close(fd); return -1; }
    for (int i = 0; i < 10; i++) { c->slot_id[i] = -1; c->eis_touch[i] = -1; }
    c->touches = 0; return fd;
}
static bool rd_open(struct cast_session* c) {
    if (c->uinput >= 0 || c->touch >= 0) return true;
    if ((c->granted & DEVICE_TOUCHSCREEN) && (c->touch = rd_open_touch(c)) < 0) return false;
    if (!(c->granted & (DEVICE_KEYBOARD | DEVICE_POINTER))) { note("RemoteDesktop %s: touch device ready", c->path); return true; }
    int fd = rd_device();
    if (fd < 0) { note("RemoteDesktop: /dev/uinput: %s", strerror(errno)); return false; }
    bool ok = !ioctl(fd, UI_SET_EVBIT, EV_KEY) && !ioctl(fd, UI_SET_EVBIT, EV_REL) && !ioctl(fd, UI_SET_EVBIT, EV_ABS) && !ioctl(fd, UI_SET_EVBIT, EV_SYN) &&
              !ioctl(fd, UI_SET_EVBIT, EV_LED) && !ioctl(fd, UI_SET_LEDBIT, LED_MISC);
    for (int k = 1; ok && k < 0x100; k++) ok = !ioctl(fd, UI_SET_KEYBIT, k);
    for (int k = BTN_LEFT; ok && k <= BTN_TASK; k++) ok = !ioctl(fd, UI_SET_KEYBIT, k);
    static const int rel[4] = {REL_X, REL_Y, REL_WHEEL, REL_HWHEEL}; for (int i = 0; ok && i < 4; i++) ok = !ioctl(fd, UI_SET_RELBIT, rel[i]);
    for (int axis = ABS_X; ok && axis <= ABS_Y; axis++) { struct uinput_abs_setup a; memset(&a, 0, sizeof(a)); a.code = (uint16_t)axis; a.absinfo.maximum = 32767; ok = !ioctl(fd, UI_ABS_SETUP, &a); }
    struct uinput_setup s; memset(&s, 0, sizeof(s)); s.id.bustype = BUS_VIRTUAL; s.id.vendor = 0x4e58; s.id.product = 0x5244; s.id.version = 1;
    snprintf(s.name, sizeof(s.name), "Aurora remote desktop");
    ok = ok && !ioctl(fd, UI_DEV_SETUP, &s) && !ioctl(fd, UI_DEV_CREATE);
    if (!ok) { note("RemoteDesktop: uinput setup failed: %s", strerror(errno)); close(fd); return false; }
    c->uinput = fd; c->rx = c->ry = c->wheel_x = c->wheel_y = 0; c->auto_shift = 0; memset(c->down, 0, sizeof(c->down));
    note("RemoteDesktop %s: input device ready (devices=%u)", c->path, (unsigned)c->granted); return true;
}
static void eis_end(struct cast_session* c);
static void rd_close(struct cast_session* c) {   /* nothing stays pressed (or touched) after the session */
    eis_end(c);
    if (c->touch >= 0) {
        struct input_event e[4]; int lifted = 0;
        for (int i = 0; i < 10; i++) if (c->slot_id[i] >= 0) { ev(&e[0], EV_ABS, ABS_MT_SLOT, i); ev(&e[1], EV_ABS, ABS_MT_TRACKING_ID, -1); ev(&e[2], EV_SYN, SYN_REPORT, 0); if (write(c->touch, e, 3 * sizeof(*e)) < 0) {} lifted++; }
        if (lifted) { ev(&e[0], EV_KEY, BTN_TOUCH, 0); ev(&e[1], EV_SYN, SYN_REPORT, 0); if (write(c->touch, e, 2 * sizeof(*e)) < 0) {} }
        ioctl(c->touch, UI_DEV_DESTROY); close(c->touch); c->touch = -1;
        note("RemoteDesktop %s: touch device removed (%d touches lifted)", c->path, lifted);
    }
    if (c->uinput < 0) return;
    int released = 0; for (unsigned k = 1; k <= KEY_MAX; k++) if (rd_pressed(c, k)) { rd_emit(c, EV_KEY, k, 0); released++; }
    ioctl(c->uinput, UI_DEV_DESTROY); close(c->uinput); c->uinput = -1;
    note("RemoteDesktop %s: input device removed (%d keys released)", c->path, released);
}
/* desk3b: a keysym through Aurora's active keymap (the layout in use, e.g. German "z" on KEY_Y, "@" = AltGr+Q): the evdev key
 * and the modifiers its level needs (1 Shift, 2 AltGr/Level3); false when no key of the active layout makes it. */
#define RD_MOD_SHIFT 1u
#define RD_MOD_LEVEL3 2u
static bool rd_keymap_sym(uint32_t sym, unsigned* code, unsigned* mods) {
    if (!xkb_map) return false;
    xkb_layout_index_t layout = keymap_group < x_xkb_keymap_num_layouts(xkb_map) ? keymap_group : 0;
    xkb_mod_index_t shift = x_xkb_keymap_mod_get_index(xkb_map, XKB_MOD_NAME_SHIFT), mod5 = x_xkb_keymap_mod_get_index(xkb_map, "Mod5"), lv3 = x_xkb_keymap_mod_get_index(xkb_map, "LevelThree");
    xkb_mod_mask_t allowed = 0, level3_bits = 0;
    if (shift != XKB_MOD_INVALID) allowed |= 1u << shift;
    if (mod5 != XKB_MOD_INVALID) { allowed |= 1u << mod5; level3_bits |= 1u << mod5; }
    if (lv3 != XKB_MOD_INVALID) { allowed |= 1u << lv3; level3_bits |= 1u << lv3; }
    int best_cost = 99; xkb_keycode_t best_key = 0; xkb_mod_mask_t best_mask = 0;
    for (xkb_keycode_t kc = x_xkb_keymap_min_keycode(xkb_map); kc <= x_xkb_keymap_max_keycode(xkb_map) && kc < 256 + 8; kc++) {
        if (kc < 9) continue;
        xkb_level_index_t levels = x_xkb_keymap_num_levels_for_key(xkb_map, kc, layout);
        for (xkb_level_index_t level = 0; level < levels && level < 8; level++) {
            const xkb_keysym_t* syms; int n = x_xkb_keymap_key_get_syms_by_level(xkb_map, kc, layout, level, &syms);
            if (n != 1 || syms[0] != sym) continue;
            xkb_mod_mask_t masks[16]; size_t m = x_xkb_keymap_key_get_mods_for_level(xkb_map, kc, layout, level, masks, 16);
            for (size_t i = 0; i < m; i++) {
                if (masks[i] & ~allowed) continue;
                int cost = __builtin_popcount(masks[i]) * 2 + (kc - 8 > 88);   /* fewer modifiers, then the main block */
                if (cost < best_cost) { best_cost = cost; best_key = kc; best_mask = masks[i]; }
            }
        }
    }
    if (!best_key) return false;
    *code = best_key - 8; *mods = (shift != XKB_MOD_INVALID && (best_mask & (1u << shift)) ? RD_MOD_SHIFT : 0) | (best_mask & level3_bits ? RD_MOD_LEVEL3 : 0);
    return true;
}
/* A keysym on the US layout: the key code (0: not on the keyboard) and whether Shift makes it. */
static unsigned rd_keysym(int32_t sym, bool* shift) {
    static const unsigned char letters[26] = {30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50, 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44};
    static const char plain[] = " '-,./;=[\\]`", shifted[] = "!@#$%^&*()\"_<>?:+{|}~";
    static const unsigned char plain_codes[] = {57, 40, 12, 51, 52, 53, 39, 13, 26, 43, 27, 41};
    static const unsigned char shifted_codes[] = {2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 40, 12, 51, 52, 53, 39, 13, 26, 43, 27, 41};
    static const struct { int32_t sym; unsigned char code; } special[] = {
        {0xff08, 14}, {0xff09, 15}, {0xff0d, 28}, {0xff1b, 1}, {0xffff, 111}, {0xff50, 102}, {0xff51, 105}, {0xff52, 103}, {0xff53, 106},
        {0xff54, 108}, {0xff55, 104}, {0xff56, 109}, {0xff57, 107}, {0xff63, 110}, {0xff67, 127}, {0xff8d, 96}, {0xff13, 119}, {0xff61, 99},
        {0xffe1, 42}, {0xffe2, 54}, {0xffe3, 29}, {0xffe4, 97}, {0xffe5, 58}, {0xffe9, 56}, {0xffea, 100}, {0xfe03, 100}, {0xffeb, 125}, {0xffec, 126}};
    *shift = false;
    if (sym >= 'a' && sym <= 'z') return letters[sym - 'a'];
    if (sym >= 'A' && sym <= 'Z') { *shift = true; return letters[sym - 'A']; }
    if (sym >= '1' && sym <= '9') return 2u + (unsigned)(sym - '1');
    if (sym == '0') return 11;
    if (sym >= 0x20 && sym < 0x7f) {
        const char* p = strchr(plain, (char)sym); if (p) return plain_codes[p - plain];
        p = strchr(shifted, (char)sym); if (p) { *shift = true; return shifted_codes[p - shifted]; }
        return 0;
    }
    for (unsigned i = 0; i < sizeof(special) / sizeof(*special); i++) if (special[i].sym == sym) return special[i].code;
    if (sym >= 0xffbe && sym <= 0xffc7) return 59u + (unsigned)(sym - 0xffbe);   /* F1-F10 */
    return sym == 0xffc8 ? 87 : sym == 0xffc9 ? 88 : 0;
}

/* ---- portal sessions ---- */
static DBusHandlerResult session_object(DBusConnection* conn, DBusMessage* m, void* data);
static const DBusObjectPathVTable session_vtable = {.message_function = session_object};
static DBusHandlerResult request_object(DBusConnection* conn, DBusMessage* m, void* data);
static const DBusObjectPathVTable request_vtable = {.message_function = request_object};
static void session_closed(struct cast_session* c, bool signal_closed) {
    if (!c->used || c->closing) return;
    c->closing = true;
    if (c->picker > 0) kill(c->picker, SIGTERM);
    if (c->pipe >= 0) { close(c->pipe); c->pipe = -1; }
    if (c->start_call) start_reply(c, 2);
    rd_close(c);
    for (int i = 0; i < c->nstreams; i++) stream_free(c->streams[i]);
    c->nstreams = 0;
    if (wl) wl_display_flush(wl);
    if (signal_closed) {
        DBusMessage* sig = dbus_message_new_signal(c->path, I_SESSION, "Closed");
        if (sig) { DBusMessageIter it, dict; dbus_message_iter_init_append(sig, &it); dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict); dbus_message_iter_close_container(&it, &dict);
            dbus_connection_send(bus, sig, NULL); dbus_message_unref(sig); }
    }
    note("session %s closed", c->path);
    dbus_connection_unregister_object_path(bus, c->path);
    pid_t picker = c->picker;
    memset(c, 0, sizeof(*c)); c->pipe = -1; c->uinput = -1; c->touch = -1; c->picker = picker > 0 ? -picker : 0;   /* a negative pid: reap it silently */
}
static DBusHandlerResult session_object(DBusConnection* conn, DBusMessage* m, void* data) {
    (void)conn; struct cast_session* c = data;
    if (dbus_message_is_method_call(m, I_SESSION, "Close")) {
        DBusMessage* r = dbus_message_new_method_return(m); if (r) { dbus_connection_send(bus, r, NULL); dbus_message_unref(r); }
        note("session %s: Close", c->path); session_closed(c, false); return DBUS_HANDLER_RESULT_HANDLED;
    }
    if (dbus_message_is_method_call(m, "org.freedesktop.DBus.Properties", "Get") || dbus_message_is_method_call(m, "org.freedesktop.DBus.Properties", "GetAll")) {
        DBusMessage* r = dbus_message_new_method_return(m); DBusMessageIter it, v, dict, entry; dbus_message_iter_init_append(r, &it); dbus_uint32_t version = 1; const char* key = "version";
        if (dbus_message_is_method_call(m, "org.freedesktop.DBus.Properties", "Get")) { dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "u", &v); dbus_message_iter_append_basic(&v, DBUS_TYPE_UINT32, &version); dbus_message_iter_close_container(&it, &v); }
        else { dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict); dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry); dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
            dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "u", &v); dbus_message_iter_append_basic(&v, DBUS_TYPE_UINT32, &version); dbus_message_iter_close_container(&entry, &v);
            dbus_message_iter_close_container(&dict, &entry); dbus_message_iter_close_container(&it, &dict); }
        dbus_connection_send(bus, r, NULL); dbus_message_unref(r); return DBUS_HANDLER_RESULT_HANDLED;
    }
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}
static DBusHandlerResult request_object(DBusConnection* conn, DBusMessage* m, void* data) {
    (void)conn; struct cast_session* c = data;
    if (dbus_message_is_method_call(m, I_REQUEST, "Close")) {
        DBusMessage* r = dbus_message_new_method_return(m); if (r) { dbus_connection_send(bus, r, NULL); dbus_message_unref(r); }
        note("Start request of %s closed by the frontend", c->path);
        if (c->start_call) start_reply(c, 2);
        if (c->picker > 0) kill(c->picker, SIGTERM);
        return DBUS_HANDLER_RESULT_HANDLED;
    }
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}
static void start_reply(struct cast_session* c, uint32_t code) {
    if (!c->start_call) return;
    DBusMessage* r = dbus_message_new_method_return(c->start_call);
    if (r) {
        DBusMessageIter it, dict, entry, v, arr, st, props, pe, pv, pair; dbus_message_iter_init_append(r, &it);
        dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &code); dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict);
        if (code == 0) {
            const char* key = "streams"; dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry); dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
            dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "a(ua{sv})", &v); dbus_message_iter_open_container(&v, DBUS_TYPE_ARRAY, "(ua{sv})", &arr);
            for (int i = 0; i < c->nstreams; i++) {
                struct stream* s = c->streams[i]; dbus_uint32_t node = s->node, type = s->kind;
                dbus_message_iter_open_container(&arr, DBUS_TYPE_STRUCT, NULL, &st); dbus_message_iter_append_basic(&st, DBUS_TYPE_UINT32, &node);
                dbus_message_iter_open_container(&st, DBUS_TYPE_ARRAY, "{sv}", &props);
                const char* k1 = "source_type"; dbus_message_iter_open_container(&props, DBUS_TYPE_DICT_ENTRY, NULL, &pe); dbus_message_iter_append_basic(&pe, DBUS_TYPE_STRING, &k1);
                dbus_message_iter_open_container(&pe, DBUS_TYPE_VARIANT, "u", &pv); dbus_message_iter_append_basic(&pv, DBUS_TYPE_UINT32, &type); dbus_message_iter_close_container(&pe, &pv); dbus_message_iter_close_container(&props, &pe);
                const char* k2 = "size"; dbus_int32_t w = s->w, h = s->h; dbus_message_iter_open_container(&props, DBUS_TYPE_DICT_ENTRY, NULL, &pe); dbus_message_iter_append_basic(&pe, DBUS_TYPE_STRING, &k2);
                dbus_message_iter_open_container(&pe, DBUS_TYPE_VARIANT, "(ii)", &pv); dbus_message_iter_open_container(&pv, DBUS_TYPE_STRUCT, NULL, &pair);
                dbus_message_iter_append_basic(&pair, DBUS_TYPE_INT32, &w); dbus_message_iter_append_basic(&pair, DBUS_TYPE_INT32, &h); dbus_message_iter_close_container(&pv, &pair);
                dbus_message_iter_close_container(&pe, &pv); dbus_message_iter_close_container(&props, &pe);
                const char* k3 = "id"; const char* id = s->key; dbus_message_iter_open_container(&props, DBUS_TYPE_DICT_ENTRY, NULL, &pe); dbus_message_iter_append_basic(&pe, DBUS_TYPE_STRING, &k3);
                dbus_message_iter_open_container(&pe, DBUS_TYPE_VARIANT, "s", &pv); dbus_message_iter_append_basic(&pv, DBUS_TYPE_STRING, &id); dbus_message_iter_close_container(&pe, &pv); dbus_message_iter_close_container(&props, &pe);
                dbus_message_iter_close_container(&st, &props); dbus_message_iter_close_container(&arr, &st);
            }
            dbus_message_iter_close_container(&v, &arr); dbus_message_iter_close_container(&entry, &v); dbus_message_iter_close_container(&dict, &entry);
            static char remote_choice[sizeof(c->choice) + 32];   /* a remote desktop session's restore data: "devices N" + its sources */
            if (c->remote) {
                const char* k = "devices"; dbus_uint32_t devices = c->granted; dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry); dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &k);
                dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "u", &v); dbus_message_iter_append_basic(&v, DBUS_TYPE_UINT32, &devices); dbus_message_iter_close_container(&entry, &v); dbus_message_iter_close_container(&dict, &entry);
                snprintf(remote_choice, sizeof(remote_choice), "devices %u\n%s", (unsigned)c->granted, c->choice);
            }
            if (c->persist && (c->choice[0] || c->remote)) {   /* restore_data (suv) + persist_mode for the frontend's token */
                const char* k = "restore_data"; const char* vendor = "aurora"; dbus_uint32_t version = 1, pm = c->persist; const char* data = c->remote ? remote_choice : c->choice; DBusMessageIter rs, inner;
                dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry); dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &k);
                dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "(suv)", &v); dbus_message_iter_open_container(&v, DBUS_TYPE_STRUCT, NULL, &rs);
                dbus_message_iter_append_basic(&rs, DBUS_TYPE_STRING, &vendor); dbus_message_iter_append_basic(&rs, DBUS_TYPE_UINT32, &version);
                dbus_message_iter_open_container(&rs, DBUS_TYPE_VARIANT, "s", &inner); dbus_message_iter_append_basic(&inner, DBUS_TYPE_STRING, &data); dbus_message_iter_close_container(&rs, &inner);
                dbus_message_iter_close_container(&v, &rs); dbus_message_iter_close_container(&entry, &v); dbus_message_iter_close_container(&dict, &entry);
                const char* k2 = "persist_mode"; dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry); dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &k2);
                dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "u", &v); dbus_message_iter_append_basic(&v, DBUS_TYPE_UINT32, &pm); dbus_message_iter_close_container(&entry, &v); dbus_message_iter_close_container(&dict, &entry);
                note("restore data given persist_mode=%u", (unsigned)pm);
            }
        }
        dbus_message_iter_close_container(&it, &dict); dbus_connection_send(bus, r, NULL); dbus_message_unref(r);
    }
    dbus_message_unref(c->start_call); c->start_call = NULL;
    if (c->request_registered) { dbus_connection_unregister_object_path(bus, c->request); c->request_registered = false; }
    if (c->remote) note("Start %s -> %u (%d streams, devices %u)", c->path, code, code == 0 ? c->nstreams : 0, code == 0 ? (unsigned)c->granted : 0u);
    else note("Start %s -> %u (%d streams)", c->path, code, code == 0 ? c->nstreams : 0);
    if (code != 0) rd_close(c);
    if (code == 0) c->started = true;
}

/* ---- the picker (aurora-app screenshare): items in the environment, the choice on a pipe ---- */
static char* env_entry(const char* key, const char* value) {
    size_t n = strlen(key) + strlen(value) + 2; char* s = malloc(n); if (!s) return NULL;
    snprintf(s, n, "%s=%s", key, value); for (char* p = s + strlen(key) + 1; *p; p++) if ((unsigned char)*p < 32 && *p != '\n' && *p != '\t') *p = ' ';
    return s;
}
static void clean(char* out, size_t size, const char* in) {   /* one picker field: no tabs or line breaks */
    snprintf(out, size, "%s", in ? in : ""); for (char* p = out; *p; p++) if ((unsigned char)*p < 32) *p = ' ';
}
static bool spawn_picker(struct cast_session* c) {
    static char items[16384]; size_t used = 0; items[0] = 0; int n = 0;
    bool sources = !c->remote || c->selected;   /* a remote desktop session shows the screen only after SelectSources */
    const char* control = c->devices == DEVICE_KEYBOARD ? "your keyboard" : c->devices == DEVICE_POINTER ? "your pointer" : c->devices == DEVICE_TOUCHSCREEN ? "the touchscreen" :
                          (c->devices & DEVICE_TOUCHSCREEN) ? "your keyboard, pointer and touchscreen" : "your keyboard and pointer";
    if (!sources) { snprintf(items, sizeof(items), "input devices\tControl %s\n", control); used = strlen(items); n = 1; }
    for (int i = 0; sources && i < output_count && (c->types & SOURCE_MONITOR); i++) if (outputs[i].name[0]) {
        char name[64], desc[128]; clean(name, sizeof(name), outputs[i].name); clean(desc, sizeof(desc), outputs[i].description);
        int k = snprintf(items + used, sizeof(items) - used, "output %s\t%s (%dx%d)\n", name, desc[0] ? desc : name, outputs[i].w, outputs[i].h);
        if (k > 0 && (size_t)k < sizeof(items) - used) { used += (size_t)k; n++; }
    }
    for (int i = 0; sources && i < window_count && (c->types & SOURCE_WINDOW); i++) if (windows[i].h && windows[i].done && !windows[i].closed && windows[i].id[0]) {
        char id[64], title[128], app[96]; clean(id, sizeof(id), windows[i].id); clean(title, sizeof(title), windows[i].title); clean(app, sizeof(app), windows[i].app_id);
        if (!strcmp(app, "nexus.screenshare")) continue;   /* not the picker itself */
        int k = snprintf(items + used, sizeof(items) - used, "window %s\t%s%s%s\n", id, title[0] ? title : app, app[0] ? " - " : "", app);
        if (k > 0 && (size_t)k < sizeof(items) - used) { used += (size_t)k; n++; }
    }
    if (!n) { note("nothing to share"); return false; }
    int p[2]; if (pipe2(p, O_CLOEXEC)) return false;
    char* env[6] = {env_entry("AURORA_DIALOG_ITEMS", items), env_entry("AURORA_DIALOG_APP", c->app[0] ? c->app : "An application"),
                    env_entry("AURORA_DIALOG_MULTIPLE", c->multiple ? "1" : "0"), env_entry("AURORA_DIALOG_TITLE", c->remote ? "Allow Remote Control" : "Share Your Screen"),
                    c->remote ? env_entry("AURORA_DIALOG_REMOTE", control) : NULL, NULL};
    pid_t pid = fork();
    if (!pid) {
        int fd = fcntl(p[1], F_DUPFD, 10); if (fd < 0) _exit(127);
        char text[32]; snprintf(text, sizeof(text), "AURORA_DIALOG_FD=%d", fd); putenv(text);
        for (int i = 0; env[i]; i++) putenv(env[i]);
        if (!getenv("WAYLAND_DISPLAY")) putenv("WAYLAND_DISPLAY=wayland-0");
        sigset_t none; sigemptyset(&none); sigprocmask(SIG_SETMASK, &none, NULL); signal(SIGCHLD, SIG_DFL);
        execl("/bin/aurora-app", "aurora-app", "screenshare", (char*)NULL); _exit(127);
    }
    for (int i = 0; env[i]; i++) free(env[i]);
    close(p[1]);
    if (pid < 0) { close(p[0]); return false; }
    fcntl(p[0], F_SETFL, O_NONBLOCK); c->picker = pid; c->pipe = p[0]; c->out_used = 0; c->out[0] = 0;
    note("picker pid=%ld for %s: %d choices", (long)pid, c->app[0] ? c->app : "-", n);
    return true;
}
static void picker_read(struct cast_session* c) {
    for (;;) {
        if (c->pipe < 0) return;
        ssize_t n = read(c->pipe, c->out + c->out_used, sizeof(c->out) - 1 - c->out_used);
        if (n > 0) { c->out_used += (size_t)n; c->out[c->out_used] = 0; if (c->out_used >= sizeof(c->out) - 1) { close(c->pipe); c->pipe = -1; } continue; }
        if (n == 0) { close(c->pipe); c->pipe = -1; }
        return;
    }
}
/* The chosen sources ("output NAME" / "window ID" lines) become streams; false: none of them exists (any more). */
static bool begin_streams(struct cast_session* c, const char* choice) {
    char copy[sizeof(c->out)]; snprintf(copy, sizeof(copy), "%s", choice); snprintf(c->choice, sizeof(c->choice), "%s", choice);
    utf8_clean(c->choice);   /* it goes back in Start's results */
    for (char* save = NULL, *line = strtok_r(copy, "\n", &save); line && c->nstreams < MAX_STREAMS; line = strtok_r(NULL, "\n", &save)) {
        struct stream* s = stream_new(c, line);
        if (!s) { note("unknown choice %s", line); continue; }
        c->streams[c->nstreams++] = s;
        if (!c->multiple) break;
    }
    if (!c->nstreams) return false;
    c->start_deadline = now_ns() + (uint64_t)START_TIMEOUT_MS * 1000000ull;
    wl_display_flush(wl); return true;
}
/* ---- restoring (persist_mode, ScreenCast v4+): xdg-desktop-portal keeps the tokens (its permission store, single use);
 * this backend gives it "restore_data" = ("aurora", 1, <the chosen sources as text>) with Start's results and gets it
 * back in SelectSources: Start then shares those sources without the picker while they exist, else the picker asks. ---- */
static void picker_done(struct cast_session* c, int status) {
    picker_read(c); if (c->pipe >= 0) { close(c->pipe); c->pipe = -1; }
    bool chosen = WIFEXITED(status) && WEXITSTATUS(status) == 0 && c->out_used;
    note("picker for %s: %s", c->path, chosen ? c->out : "cancelled");
    if (!c->start_call) return;
    if (!chosen) { start_reply(c, 1); return; }
    char sources[sizeof(c->out)]; size_t used = 0; sources[0] = 0;   /* "input ..." is the remote-control consent itself */
    for (const char* line = c->out; *line; ) {
        size_t n = strcspn(line, "\n"); if (strncmp(line, "input ", 6) && n && used + n + 2 < sizeof(sources)) { memcpy(sources + used, line, n); used += n; sources[used++] = '\n'; sources[used] = 0; }
        line += n; if (*line) line++;
    }
    if (c->remote) {
        c->granted = c->devices; if (!rd_open(c)) { start_reply(c, 2); return; }
        if (!c->selected) { c->choice[0] = 0; start_reply(c, 0); return; }   /* no screen asked for: nothing to wait for */
    }
    if (!pipewire_up()) { start_reply(c, 2); return; }
    if (!begin_streams(c, sources)) { start_reply(c, 2); return; }
}
bool screencast_child(pid_t pid, int status) {
    for (int i = 0; i < MAX_SESSIONS; i++) {
        struct cast_session* c = &sessions[i];
        if (c->picker == -pid) { c->picker = 0; return true; }   /* the session ended while its picker ran */
        if (c->used && c->picker == pid) { c->picker = 0; picker_done(c, status); return true; }
    }
    return false;
}

/* ---- D-Bus methods ---- */
static bool args(DBusMessage* m, const char** handle, const char** session, const char** app, DBusMessageIter* options, bool parent) {
    DBusMessageIter it; if (!dbus_message_iter_init(m, &it)) return false;
    const char** strings[3] = {handle, session, app};
    for (int i = 0; i < 3; i++) {
        int type = dbus_message_iter_get_arg_type(&it); if (type != (i < 2 ? DBUS_TYPE_OBJECT_PATH : DBUS_TYPE_STRING)) return false;
        dbus_message_iter_get_basic(&it, strings[i]); dbus_message_iter_next(&it);
    }
    if (parent) { if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING) return false; dbus_message_iter_next(&it); }
    if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_ARRAY) return false;
    *options = it; return true;
}
/* restore_data (suv) from the frontend: ours = ("aurora", 1, <s choice>); persist_mode alongside. */
static void read_restore(struct cast_session* c, DBusMessage* m, DBusMessageIter* options) {
    uint32_t persist = 0; if (option_u32(options, "persist_mode", &persist) && persist <= 2) c->persist = persist;
    DBusMessageIter rv, rs, inner;
    if (option(options, "restore_data", &rv) && dbus_message_iter_get_arg_type(&rv) == DBUS_TYPE_STRUCT && portal_frontend(m)) {
        const char* vendor = ""; dbus_uint32_t version = 0; dbus_message_iter_recurse(&rv, &rs);
        if (dbus_message_iter_get_arg_type(&rs) == DBUS_TYPE_STRING) { dbus_message_iter_get_basic(&rs, &vendor); dbus_message_iter_next(&rs); }
        if (dbus_message_iter_get_arg_type(&rs) == DBUS_TYPE_UINT32) { dbus_message_iter_get_basic(&rs, &version); dbus_message_iter_next(&rs); }
        if (!strcmp(vendor, "aurora") && version == 1 && dbus_message_iter_get_arg_type(&rs) == DBUS_TYPE_VARIANT) {
            dbus_message_iter_recurse(&rs, &inner); if (dbus_message_iter_get_arg_type(&inner) == DBUS_TYPE_STRING) { const char* s; dbus_message_iter_get_basic(&inner, &s); snprintf(c->restore, sizeof(c->restore), "%s", s); } }
    }
}
/* Start with restore data: the same devices/sources again without asking while they exist; false: the picker asks. */
static bool restore_session(struct cast_session* c, bool sources) {
    const char* rest = c->restore;
    if (c->remote) {
        unsigned devices = 0; int used = 0;
        if (sscanf(rest, "devices %u%n", &devices, &used) != 1 || !(devices & c->devices)) { note("restore data of %s not for this request: the picker asks", c->path); return false; }
        rest += used; while (*rest == '\n') rest++;
        c->granted = devices & c->devices;
        if (!rd_open(c)) { start_reply(c, 2); return true; }
    }
    if (sources && (!rest[0] || !pipewire_up() || !begin_streams(c, rest))) {
        note("restore data not usable for %s (the source is gone): the picker asks", c->path); rd_close(c); c->granted = 0; return false;
    }
    note("restored %s: %s", c->path, c->restore);
    if (!sources) { c->choice[0] = 0; start_reply(c, 0); }   /* devices only: no streams to wait for */
    return true;
}
/* A session belongs to the connection that made it (the portal frontend). Its answers carry the streams and the restore
 * data, so nobody else may start it or choose its sources. */
static bool by_creator(const struct cast_session* c, DBusMessage* m, const char* member) {
    const char* sender = dbus_message_get_sender(m); if (sender && !strcmp(sender, c->creator)) return true;
    note("%s %s: %s from %s refused (not the session's portal)", c->remote ? "RemoteDesktop" : "session", c->path, member, sender ? sender : "-");
    DBusMessage* r = dbus_message_new_error(m, "org.freedesktop.DBus.Error.AccessDenied", "not the session's portal"); if (r) { dbus_connection_send(bus, r, NULL); dbus_message_unref(r); }
    return false;
}
static DBusHandlerResult cast_call(DBusMessage* m, const char* member, bool remote) {
    const char *handle, *path, *app; DBusMessageIter options;
    bool start = !strcmp(member, "Start");
    if (strcmp(member, "CreateSession") && strcmp(member, remote ? "SelectDevices" : "SelectSources") && !start) return fail(m, remote ? "unknown RemoteDesktop method" : "unknown ScreenCast method");
    if (!args(m, &handle, &path, &app, &options, start)) return fail(m, remote ? "RemoteDesktop: (o o s [s] a{sv}) expected" : "ScreenCast: (o o s [s] a{sv}) expected");
    if (!strcmp(member, "CreateSession")) {
        if (session_at(path)) return fail(m, "session exists");
        if (strlen(path) >= sizeof(((struct cast_session*)0)->path)) return fail(m, "the session's object path is too long");
        struct cast_session* c = NULL; for (int i = 0; i < MAX_SESSIONS && !c; i++) if (!sessions[i].used && sessions[i].picker == 0) c = &sessions[i];
        if (!c) { reply_empty(m, 2); note("CreateSession refused: %d sessions", MAX_SESSIONS); return DBUS_HANDLER_RESULT_HANDLED; }
        memset(c, 0, sizeof(*c)); c->pipe = -1; c->uinput = -1; c->touch = -1; snprintf(c->path, sizeof(c->path), "%s", path); snprintf(c->app, sizeof(c->app), "%s", app);
        c->types = SOURCE_MONITOR; c->cursor = CURSOR_HIDDEN; c->remote = remote; c->devices = remote ? DEVICE_KEYBOARD | DEVICE_POINTER : 0;
        const char* sender = dbus_message_get_sender(m); snprintf(c->creator, sizeof(c->creator), "%s", sender ? sender : "");   /* only it may drive the session */
        if (!dbus_connection_register_object_path(bus, c->path, &session_vtable, c)) { reply_empty(m, 2); return DBUS_HANDLER_RESULT_HANDLED; }
        c->used = true; note("CreateSession %s app=%s%s", c->path, app[0] ? app : "-", remote ? " (remote desktop)" : "");
        reply_empty(m, 0); return DBUS_HANDLER_RESULT_HANDLED;
    }
    struct cast_session* c = session_at(path);
    if (!c || (remote && !c->remote) || (start && c->remote != remote)) { reply_empty(m, 2); return DBUS_HANDLER_RESULT_HANDLED; }
    if (!by_creator(c, m, member)) return DBUS_HANDLER_RESULT_HANDLED;
    if (!strcmp(member, "SelectSources")) {   /* also for a remote desktop session: it then shares the screen too */
        uint32_t types = SOURCE_MONITOR, cursor = CURSOR_HIDDEN;
        if (option_u32(&options, "types", &types) && (!types || (types & ~(SOURCE_MONITOR | SOURCE_WINDOW)))) {
            if (types & (SOURCE_MONITOR | SOURCE_WINDOW)) types &= SOURCE_MONITOR | SOURCE_WINDOW; else { reply_empty(m, 2); return DBUS_HANDLER_RESULT_HANDLED; }   /* virtual: not offered */
        }
        if (option_u32(&options, "cursor_mode", &cursor) && cursor != CURSOR_HIDDEN && cursor != CURSOR_EMBEDDED) cursor = CURSOR_EMBEDDED;   /* metadata: embedded instead */
        c->types = types; c->cursor = cursor; c->multiple = option_bool(&options, "multiple"); c->selected = true;
        if (!c->remote) read_restore(c, m, &options);   /* a remote desktop session persists through SelectDevices */
        note("SelectSources %s types=%u cursor=%u multiple=%d persist=%u restore=%s", c->path, types, cursor, c->multiple, (unsigned)c->persist, c->restore[0] ? c->restore : "-");
        reply_empty(m, 0); return DBUS_HANDLER_RESULT_HANDLED;
    }
    if (!strcmp(member, "SelectDevices")) {
        uint32_t types = DEVICE_KEYBOARD | DEVICE_POINTER; option_u32(&options, "types", &types);
        if (!(types & (DEVICE_KEYBOARD | DEVICE_POINTER | DEVICE_TOUCHSCREEN))) { reply_empty(m, 2); note("SelectDevices %s: types=%u not offered", c->path, (unsigned)types); return DBUS_HANDLER_RESULT_HANDLED; }
        c->devices = types & (DEVICE_KEYBOARD | DEVICE_POINTER | DEVICE_TOUCHSCREEN); read_restore(c, m, &options);
        note("SelectDevices %s types=%u persist=%u restore=%s", c->path, (unsigned)c->devices, (unsigned)c->persist, c->restore[0] ? "yes" : "-");
        reply_empty(m, 0); return DBUS_HANDLER_RESULT_HANDLED;
    }
    /* Start */
    if (c->start_call || c->started || c->picker > 0) { reply_empty(m, 2); return DBUS_HANDLER_RESULT_HANDLED; }
    bool sources = !c->remote || c->selected;
    if (sources && !aurora_up()) { reply_empty(m, 2); return DBUS_HANDLER_RESULT_HANDLED; }
    if (!sources && aurora_up()) wl_display_roundtrip(wl);   /* desk3b: an input-only session too (displays, keymap) */
    if (sources) wl_display_roundtrip(wl);   /* the current windows */
    c->start_call = dbus_message_ref(m);
    if (strlen(handle) < sizeof(c->request) && dbus_connection_register_object_path(bus, handle, &request_vtable, c)) { snprintf(c->request, sizeof(c->request), "%s", handle); c->request_registered = true; }
    if (c->restore[0] && restore_session(c, sources)) return DBUS_HANDLER_RESULT_HANDLED;
    if (!spawn_picker(c)) start_reply(c, 2);
    return DBUS_HANDLER_RESULT_HANDLED;
}
DBusHandlerResult screencast_call(DBusMessage* m, const char* member) { return cast_call(m, member, false); }

/* ---- RemoteDesktop Notify* methods: (o session_handle, a{sv} options, ...) from the frontend that created the session ---- */
static DBusHandlerResult error_reply(DBusMessage* m, const char* name, const char* text) {
    DBusMessage* r = dbus_message_new_error(m, name, text); if (r) { dbus_connection_send(bus, r, NULL); dbus_message_unref(r); }
    return DBUS_HANDLER_RESULT_HANDLED;
}
static DBusHandlerResult done(DBusMessage* m) { DBusMessage* r = dbus_message_new_method_return(m); if (r) { dbus_connection_send(bus, r, NULL); dbus_message_unref(r); } return DBUS_HANDLER_RESULT_HANDLED; }
static bool take(DBusMessageIter* it, int type, void* out) { if (dbus_message_iter_get_arg_type(it) != type) return false; dbus_message_iter_get_basic(it, out); dbus_message_iter_next(it); return true; }
static bool sane(double v) { return v == v && v > -100000.0 && v < 100000.0; }   /* not NaN, not absurd */
static int64_t whole(double v) { return (int64_t)v; }   /* toward zero */
/* desk3b: a window's desktop rectangle (Aurora's control socket "capture-windows", the identifier of its capture source) */
static bool window_rect(const char* id, int* x, int* y, int* w, int* h) {
    const char* run = getenv("XDG_RUNTIME_DIR"); if (!run || strlen(run) > 80) return false;
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); if (s < 0) return false;
    struct sockaddr_un a = {.sun_family = AF_UNIX}; snprintf(a.sun_path, sizeof(a.sun_path), "%s/aurora-control", run);
    struct timeval tv = {3, 0}; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    static char buf[32768]; size_t used = 0; bool found = false;
    if (!connect(s, (struct sockaddr*)&a, sizeof(a)) && write(s, "capture-windows\n", 16) == 16) {
        ssize_t r; while (used < sizeof(buf) - 1 && (r = read(s, buf + used, sizeof(buf) - 1 - used)) > 0) { used += (size_t)r; buf[used] = 0; if (strstr(buf, "\nOK") || !strncmp(buf, "OK", 2) || strstr(buf, "ERROR")) break; }
    }
    close(s); buf[used] = 0;
    for (char* save = NULL, *line = strtok_r(buf, "\n", &save); line && !found; line = strtok_r(NULL, "\n", &save)) {
        char wid[64]; int minimized = 1, ws = 0;
        if (sscanf(line, "window id=%63s x=%d y=%d w=%d h=%d minimized=%d workspace=%d", wid, x, y, w, h, &minimized, &ws) == 7 && !strcmp(wid, id) && !minimized && *w > 0 && *h > 0) found = true;
    }
    return found;
}
static void desktop_box(int* x0, int* y0, int* x1, int* y1) {   /* the bounding box of the displays */
    *x0 = *y0 = 0; *x1 = *y1 = 1;
    for (int k = 0; k < output_count; k++) {
        const struct output* o = &outputs[k]; if (o->w <= 0 || o->h <= 0) continue;
        if (!k || o->x < *x0) *x0 = o->x; if (!k || o->y < *y0) *y0 = o->y;
        if (!k || o->x + o->w > *x1) *x1 = o->x + o->w; if (!k || o->y + o->h > *y1) *y1 = o->y + o->h;
    }
}
/* a point of a stream (screen: that display, window: that window) in desktop coordinates; false (why) if it has none */
static bool stream_point(struct cast_session* c, uint32_t node, double dx, double dy, int64_t* x, int64_t* y, const char** why) {
    struct stream* s = NULL; for (int k = 0; k < c->nstreams && !s; k++) if (c->streams[k]->node == node) s = c->streams[k];
    if (!s) { *why = "not a stream of this session"; return false; }
    int64_t px = whole(dx), py = whole(dy);
    if (s->kind == SOURCE_MONITOR) {
        struct output* o = NULL; for (int k = 0; k < output_count && !o; k++) if (!strcmp(outputs[k].name, s->key)) o = &outputs[k];
        if (!o || o->w < 2 || o->h < 2) { *why = "the stream's display is gone"; return false; }
        if (px < 0) px = 0; if (py < 0) py = 0; if (px >= o->w) px = o->w - 1; if (py >= o->h) py = o->h - 1;
        *x = o->x + px; *y = o->y + py; return true;
    }
    int wx, wy, ww, wh;
    if (!window_rect(s->key, &wx, &wy, &ww, &wh)) { *why = "the stream's window is gone or minimized"; return false; }
    if (px < 0) px = 0; if (py < 0) py = 0; if (px >= ww) px = ww - 1; if (py >= wh) py = wh - 1;
    *x = wx + px; *y = wy + py; return true;
}
/* the pointer to a desktop point: the console's absolute range covers the first display; elsewhere its corner + relative */
static void rd_pointer_to(struct cast_session* c, int64_t x, int64_t y, bool sync) {
    struct input_event e[8]; int n = 0;
    struct output* first = output_count ? &outputs[0] : NULL;
    if (!first || first->w < 2 || first->h < 2) return;
    if (x >= first->x && y >= first->y && x < first->x + first->w && y < first->y + first->h) {
        int64_t lx = x - first->x, ly = y - first->y;
        ev(&e[n++], EV_ABS, ABS_X, (int)((lx * 32767 + first->w - 2) / (first->w - 1))); ev(&e[n++], EV_ABS, ABS_Y, (int)((ly * 32767 + first->h - 2) / (first->h - 1)));
        if (sync) ev(&e[n++], EV_SYN, SYN_REPORT, 0);
    } else {
        ev(&e[n++], EV_ABS, ABS_X, 0); ev(&e[n++], EV_ABS, ABS_Y, 0); ev(&e[n++], EV_SYN, SYN_REPORT, 0);
        ev(&e[n++], EV_REL, REL_X, (int)(x - first->x)); ev(&e[n++], EV_REL, REL_Y, (int)(y - first->y)); if (sync) ev(&e[n++], EV_SYN, SYN_REPORT, 0);
    }
    rd_write(c, e, n); c->rx = c->ry = 0;
}
/* touch: a desktop point to the device's 0..32767 over the desktop box; slot = the protocol's slot (0..9) */
static void rd_touch(struct cast_session* c, int kind, unsigned slot, int64_t x, int64_t y, bool sync) {   /* kind: 0 down, 1 motion, 2 up */
    if (c->touch < 0 || slot >= 10) return;
    struct input_event e[8]; int n = 0; int x0, y0, x1, y1; desktop_box(&x0, &y0, &x1, &y1);
    int64_t span_x = x1 - x0 - 1 > 0 ? x1 - x0 - 1 : 1, span_y = y1 - y0 - 1 > 0 ? y1 - y0 - 1 : 1;
    int rx = (int)(((x - x0) * 32767 + span_x - 1) / span_x), ry = (int)(((y - y0) * 32767 + span_y - 1) / span_y);
    if (rx < 0) rx = 0; if (rx > 32767) rx = 32767; if (ry < 0) ry = 0; if (ry > 32767) ry = 32767;
    ev(&e[n++], EV_ABS, ABS_MT_SLOT, (int)slot);
    if (kind == 0) { c->slot_id[slot] = c->next_tracking++ & 0xFFFF; ev(&e[n++], EV_ABS, ABS_MT_TRACKING_ID, c->slot_id[slot]); if (!c->touches++) ev(&e[n++], EV_KEY, BTN_TOUCH, 1); }
    if (kind == 2) { c->slot_id[slot] = -1; ev(&e[n++], EV_ABS, ABS_MT_TRACKING_ID, -1); if (c->touches && !--c->touches) ev(&e[n++], EV_KEY, BTN_TOUCH, 0); }
    else { ev(&e[n++], EV_ABS, ABS_MT_POSITION_X, rx); ev(&e[n++], EV_ABS, ABS_MT_POSITION_Y, ry); if (slot == 0) { ev(&e[n++], EV_ABS, ABS_X, rx); ev(&e[n++], EV_ABS, ABS_Y, ry); } }
    if (sync) ev(&e[n++], EV_SYN, SYN_REPORT, 0);
    if (write(c->touch, e, (size_t)n * sizeof(*e)) < 0) note("RemoteDesktop %s: touch write: %s", c->path, strerror(errno));
}
static DBusHandlerResult connect_to_eis(DBusMessage* m);
DBusHandlerResult remote_call(DBusMessage* m, const char* member) {
    if (!strcmp(member, "CreateSession") || !strcmp(member, "SelectDevices") || !strcmp(member, "Start")) return cast_call(m, member, true);
    if (!strcmp(member, "ConnectToEIS")) return connect_to_eis(m);
    bool pointer = !strncmp(member, "NotifyPointer", 13), keyboard = !strncmp(member, "NotifyKeyboard", 14), touch = !strncmp(member, "NotifyTouch", 11);
    if (!pointer && !keyboard && !touch) return fail(m, "unknown RemoteDesktop method");
    DBusMessageIter it; const char* path = NULL;
    if (!dbus_message_iter_init(m, &it) || !take(&it, DBUS_TYPE_OBJECT_PATH, &path) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_ARRAY) return fail(m, "RemoteDesktop: (o a{sv} ...) expected");
    DBusMessageIter options = it; dbus_message_iter_next(&it);
    struct cast_session* c = session_at(path);
    if (!c || !c->remote || !c->started || (touch ? c->touch < 0 : c->uinput < 0)) return error_reply(m, "org.freedesktop.DBus.Error.AccessDenied", "no started remote desktop session");
    if (!by_creator(c, m, member)) return DBUS_HANDLER_RESULT_HANDLED;
    if (!(c->granted & (touch ? DEVICE_TOUCHSCREEN : pointer ? DEVICE_POINTER : DEVICE_KEYBOARD))) return error_reply(m, "org.freedesktop.DBus.Error.AccessDenied", "device not granted");
    if (c->eis) return error_reply(m, "org.freedesktop.DBus.Error.AccessDenied", "the session sends its input through EIS");
    struct input_event e[6]; double dx, dy; dbus_uint32_t u, state; dbus_int32_t i;
    if (!strcmp(member, "NotifyPointerMotion")) {
        if (!take(&it, DBUS_TYPE_DOUBLE, &dx) || !take(&it, DBUS_TYPE_DOUBLE, &dy) || !sane(dx) || !sane(dy)) return fail(m, "NotifyPointerMotion: (o a{sv} d d)");
        c->rx += dx; c->ry += dy; int64_t x = whole(c->rx), y = whole(c->ry); c->rx -= (double)x; c->ry -= (double)y; int n = 0;
        if (x) ev(&e[n++], EV_REL, REL_X, (int)x);
        if (y) ev(&e[n++], EV_REL, REL_Y, (int)y);
        if (n) { ev(&e[n++], EV_SYN, SYN_REPORT, 0); rd_write(c, e, n); }
        return done(m);
    }
    if (!strcmp(member, "NotifyPointerMotionAbsolute")) {   /* screen streams and (desk3b) window streams */
        if (!take(&it, DBUS_TYPE_UINT32, &u) || !take(&it, DBUS_TYPE_DOUBLE, &dx) || !take(&it, DBUS_TYPE_DOUBLE, &dy) || !sane(dx) || !sane(dy)) return fail(m, "NotifyPointerMotionAbsolute: (o a{sv} u d d)");
        int64_t x, y; const char* why = "";
        if (!stream_point(c, u, dx, dy, &x, &y, &why)) return fail(m, why);
        rd_pointer_to(c, x, y, true);
        note("RemoteDesktop %s: pointer to %lld,%lld (desktop) from stream %u", c->path, (long long)x, (long long)y, (unsigned)u);
        return done(m);
    }
    if (!strcmp(member, "NotifyTouchDown") || !strcmp(member, "NotifyTouchMotion")) {   /* (o a{sv} u stream, u slot, d x, d y) */
        dbus_uint32_t slot;
        if (!take(&it, DBUS_TYPE_UINT32, &u) || !take(&it, DBUS_TYPE_UINT32, &slot) || !take(&it, DBUS_TYPE_DOUBLE, &dx) || !take(&it, DBUS_TYPE_DOUBLE, &dy) || !sane(dx) || !sane(dy) || slot >= 10) {
            note("RemoteDesktop %s: touch refused (bad arguments or slot)", c->path); return fail(m, "NotifyTouch: (o a{sv} u u d d), slot 0..9"); }
        bool down = member[11] == 'D';
        if (down ? c->slot_id[slot] >= 0 : c->slot_id[slot] < 0) { note("RemoteDesktop %s: touch refused (slot %u %s)", c->path, (unsigned)slot, down ? "down already" : "not down"); return fail(m, down ? "the slot is down already" : "the slot is not down"); }
        int64_t x, y; const char* why = "";
        if (!stream_point(c, u, dx, dy, &x, &y, &why)) return fail(m, why);
        rd_touch(c, down ? 0 : 1, slot, x, y, true);
        if (down) note("RemoteDesktop %s: touch %u down at %lld,%lld (desktop)", c->path, (unsigned)slot, (long long)x, (long long)y);
        return done(m);
    }
    if (!strcmp(member, "NotifyTouchUp")) {
        dbus_uint32_t slot;
        if (!take(&it, DBUS_TYPE_UINT32, &slot) || slot >= 10 || c->slot_id[slot] < 0) { note("RemoteDesktop %s: touch refused (up of a slot that is not down)", c->path); return fail(m, "NotifyTouchUp: (o a{sv} u), a slot that is down"); }
        rd_touch(c, 2, slot, 0, 0, true); note("RemoteDesktop %s: touch %u up", c->path, (unsigned)slot);
        return done(m);
    }
    if (!strcmp(member, "NotifyPointerButton")) {
        if (!take(&it, DBUS_TYPE_INT32, &i) || !take(&it, DBUS_TYPE_UINT32, &state) || i < BTN_LEFT || i > BTN_TASK || state > 1) return fail(m, "NotifyPointerButton: (o a{sv} i u), a BTN_* code, state 0/1");
        rd_emit(c, EV_KEY, (unsigned)i, (int)state); note("RemoteDesktop %s: button %d %s", c->path, (int)i, state ? "pressed" : "released");
        return done(m);
    }
    if (!strcmp(member, "NotifyPointerAxis")) {   /* smooth scrolling in pixels: 10 per wheel step, as Aurora's wheel */
        if (!take(&it, DBUS_TYPE_DOUBLE, &dx) || !take(&it, DBUS_TYPE_DOUBLE, &dy) || !sane(dx) || !sane(dy)) return fail(m, "NotifyPointerAxis: (o a{sv} d d)");
        c->wheel_x += dx / 10.0; c->wheel_y += dy / 10.0; int64_t sx = whole(c->wheel_x), sy = whole(c->wheel_y); c->wheel_x -= (double)sx; c->wheel_y -= (double)sy;
        DBusMessageIter v; dbus_bool_t finish = 0; if (option(&options, "finish", &v) && dbus_message_iter_get_arg_type(&v) == DBUS_TYPE_BOOLEAN) dbus_message_iter_get_basic(&v, &finish);
        if (finish) c->wheel_x = c->wheel_y = 0;
        int n = 0; if (sy) ev(&e[n++], EV_REL, REL_WHEEL, (int)-sy); if (sx) ev(&e[n++], EV_REL, REL_HWHEEL, (int)sx);
        if (n) { ev(&e[n++], EV_SYN, SYN_REPORT, 0); rd_write(c, e, n); }
        return done(m);
    }
    if (!strcmp(member, "NotifyPointerAxisDiscrete")) {
        if (!take(&it, DBUS_TYPE_UINT32, &u) || !take(&it, DBUS_TYPE_INT32, &i) || u > 1 || i < -1000 || i > 1000) return fail(m, "NotifyPointerAxisDiscrete: (o a{sv} u i), axis 0/1");
        if (i) rd_emit(c, EV_REL, u ? REL_HWHEEL : REL_WHEEL, u ? (int)i : (int)-i);
        note("RemoteDesktop %s: scroll axis=%u steps=%d", c->path, (unsigned)u, (int)i);
        return done(m);
    }
    if (!strcmp(member, "NotifyKeyboardKeycode")) {
        if (!take(&it, DBUS_TYPE_INT32, &i) || !take(&it, DBUS_TYPE_UINT32, &state) || i < 1 || i > 0xFF || state > 1) { note("RemoteDesktop %s: keycode refused", c->path); return fail(m, "NotifyKeyboardKeycode: (o a{sv} i u), an evdev key 1..255, state 0/1"); }
        rd_emit(c, EV_KEY, (unsigned)i, (int)state); note("RemoteDesktop %s: key %d %s", c->path, (int)i, state ? "pressed" : "released");
        return done(m);
    }
    if (!strcmp(member, "NotifyKeyboardKeysym")) {   /* through the active keymap (desk3b), the US table when there is none */
        bool shift = false; unsigned code = 0, mods = 0; bool active = false;
        if (!take(&it, DBUS_TYPE_INT32, &i) || !take(&it, DBUS_TYPE_UINT32, &state) || state > 1) return fail(m, "NotifyKeyboardKeysym: (o a{sv} i u), state 0/1");
        if (aurora_up() && (wl_display_roundtrip(wl), rd_keymap_sym((uint32_t)i, &code, &mods))) active = true;
        else if ((code = rd_keysym(i, &shift))) mods = shift ? RD_MOD_SHIFT : 0;
        if (!code) { note("RemoteDesktop %s: keysym 0x%x refused (no key of the active layout)", c->path, (unsigned)i); return fail(m, "NotifyKeyboardKeysym: a keysym no key of the active layout makes"); }
        if (state) {
            unsigned add = 0;
            if ((mods & RD_MOD_SHIFT) && !rd_pressed(c, KEY_LEFTSHIFT) && !rd_pressed(c, KEY_RIGHTSHIFT)) { rd_emit(c, EV_KEY, KEY_LEFTSHIFT, 1); add |= RD_MOD_SHIFT; }
            if ((mods & RD_MOD_LEVEL3) && !rd_pressed(c, KEY_RIGHTALT)) { rd_emit(c, EV_KEY, KEY_RIGHTALT, 1); add |= RD_MOD_LEVEL3; }
            rd_emit(c, EV_KEY, code, 1);
            if (add) { c->auto_shift = (int)code; c->auto_mods = add; }
        } else {
            rd_emit(c, EV_KEY, code, 0);
            if (c->auto_shift == (int)code) {
                if (c->auto_mods & RD_MOD_LEVEL3) rd_emit(c, EV_KEY, KEY_RIGHTALT, 0);
                if (c->auto_mods & RD_MOD_SHIFT) rd_emit(c, EV_KEY, KEY_LEFTSHIFT, 0);
                c->auto_shift = 0; c->auto_mods = 0;
            }
        }
        note("RemoteDesktop %s: keysym 0x%x -> key %u%s%s %s (%s)", c->path, (unsigned)i, code, mods & RD_MOD_SHIFT ? "+shift" : "", mods & RD_MOD_LEVEL3 ? "+altgr" : "",
             state ? "pressed" : "released", active ? "active keymap" : "US table");
        return done(m);
    }
    return fail(m, "unknown RemoteDesktop method");
}

static DBusHandlerResult properties(DBusMessage* m, const char* member, const char* const* keys, const dbus_uint32_t* values, int count) {
    const char *iface = NULL, *name = NULL; DBusError e; dbus_error_init(&e);
    bool get = !strcmp(member, "Get");
    if (get ? !dbus_message_get_args(m, &e, DBUS_TYPE_STRING, &iface, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID) : !dbus_message_get_args(m, &e, DBUS_TYPE_STRING, &iface, DBUS_TYPE_INVALID)) { dbus_error_free(&e); return fail(m, "bad Properties call"); }
    DBusMessage* r = dbus_message_new_method_return(m); DBusMessageIter it, v, dict, entry; dbus_message_iter_init_append(r, &it);
    if (get) {
        int k = -1; for (int i = 0; i < count; i++) if (!strcmp(name, keys[i])) k = i;
        if (k < 0) { dbus_message_unref(r); return fail(m, "no such property"); }
        dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "u", &v); dbus_message_iter_append_basic(&v, DBUS_TYPE_UINT32, &values[k]); dbus_message_iter_close_container(&it, &v);
    } else {
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict);
        for (int i = 0; i < count; i++) { dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry); dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &keys[i]);
            dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "u", &v); dbus_message_iter_append_basic(&v, DBUS_TYPE_UINT32, &values[i]); dbus_message_iter_close_container(&entry, &v); dbus_message_iter_close_container(&dict, &entry); }
        dbus_message_iter_close_container(&it, &dict);
    }
    dbus_connection_send(bus, r, NULL); dbus_message_unref(r); return DBUS_HANDLER_RESULT_HANDLED;
}
DBusHandlerResult screencast_properties(DBusMessage* m, const char* member) {
    static const char* const keys[3] = {"version", "AvailableSourceTypes", "AvailableCursorModes"};
    static const dbus_uint32_t values[3] = {5, SOURCE_MONITOR | SOURCE_WINDOW, CURSOR_HIDDEN | CURSOR_EMBEDDED};
    return properties(m, member, keys, values, 3);
}
DBusHandlerResult remote_properties(DBusMessage* m, const char* member) {
    static const char* const keys[2] = {"version", "AvailableDeviceTypes"};
    static const dbus_uint32_t values[2] = {2, DEVICE_KEYBOARD | DEVICE_POINTER | DEVICE_TOUCHSCREEN};
    return properties(m, member, keys, values, 2);
}

/* ---- RemoteDesktop.ConnectToEIS (desk3b): an EIS server per session through libeis (libeis.so.1, media_install.py
 * remotedesktop; loaded on first use). The client (libei, e.g. Input Leap, Deskflow, RustDesk) gets the socket's other end
 * as the method's fd; it may only send (a receiver context is refused) and only the devices the user allowed: a
 * relative pointer, an absolute pointer and a touchscreen whose regions are Aurora's displays (desktop coordinates), a
 * keyboard with Aurora's active XKB keymap. Its events go into the session's uinput devices exactly as Notify* calls do,
 * each libei frame one SYN_REPORT. Notify* calls are refused once a session has EIS (as xdg-desktop-portal does). ---- */
#define EIS_FUNCS(X) X(eis_new) X(eis_setup_backend_fd) X(eis_backend_fd_add_client) X(eis_get_fd) X(eis_dispatch) X(eis_get_event) \
    X(eis_event_unref) X(eis_event_get_type) X(eis_event_get_client) X(eis_event_get_seat) X(eis_event_get_device) X(eis_event_seat_has_capability) \
    X(eis_client_is_sender) X(eis_client_get_name) X(eis_client_connect) X(eis_client_disconnect) X(eis_client_new_seat) \
    X(eis_seat_configure_capability) X(eis_seat_add) X(eis_seat_unref) X(eis_seat_new_device) X(eis_device_configure_name) \
    X(eis_device_configure_capability) X(eis_device_configure_type) X(eis_device_new_region) X(eis_region_set_size) X(eis_region_set_offset) \
    X(eis_region_add) X(eis_region_unref) X(eis_device_new_keymap) X(eis_keymap_add) X(eis_keymap_unref) X(eis_device_add) X(eis_device_resume) \
    X(eis_device_unref) X(eis_device_remove) X(eis_unref) \
    X(eis_event_pointer_get_dx) X(eis_event_pointer_get_dy) X(eis_event_pointer_get_absolute_x) X(eis_event_pointer_get_absolute_y) \
    X(eis_event_button_get_button) X(eis_event_button_get_is_press) X(eis_event_scroll_get_dx) X(eis_event_scroll_get_dy) \
    X(eis_event_scroll_get_discrete_dy) X(eis_event_scroll_get_discrete_dx) X(eis_event_keyboard_get_key) X(eis_event_keyboard_get_key_is_press) \
    X(eis_event_touch_get_id) X(eis_event_touch_get_x) X(eis_event_touch_get_y)
#define EIS_DECLARE(name) static __typeof__(name)* e_##name;
EIS_FUNCS(EIS_DECLARE)
static bool eis_loaded, eis_failed;
static bool eis_load(void) {
    if (eis_loaded || eis_failed) return eis_loaded;
    void* lib = dlopen("libeis.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) { note("ConnectToEIS: libeis.so.1: %s", dlerror()); eis_failed = true; return false; }
#define EIS_LOAD(name) if (!(e_##name = (__typeof__(name)*)dlsym(lib, #name))) { note("ConnectToEIS: libeis lacks %s", #name); eis_failed = true; return false; }
    EIS_FUNCS(EIS_LOAD)
    eis_loaded = true; return true;
}
static void eis_drop(struct eis_device** d) { if (*d) { e_eis_device_remove(*d); e_eis_device_unref(*d); *d = NULL; } }
static void eis_end(struct cast_session* c) {
    if (!c->eis) return;
    eis_drop(&c->d_rel); eis_drop(&c->d_abs); eis_drop(&c->d_kbd); eis_drop(&c->d_touch);
    e_eis_unref(c->eis); c->eis = NULL; note("RemoteDesktop %s: EIS server closed", c->path);
}
static void eis_regions(struct eis_device* d) {   /* one region per display, in desktop coordinates */
    for (int k = 0; k < output_count; k++) {
        const struct output* o = &outputs[k]; if (o->w <= 0 || o->h <= 0 || o->x < 0 || o->y < 0) continue;
        struct eis_region* r = e_eis_device_new_region(d); if (!r) continue;
        e_eis_region_set_offset(r, (uint32_t)o->x, (uint32_t)o->y); e_eis_region_set_size(r, (uint32_t)o->w, (uint32_t)o->h); e_eis_region_add(r); e_eis_region_unref(r);
    }
}
static struct eis_device* eis_device(struct eis_seat* seat, const char* name, const enum eis_device_capability* caps, int ncaps, bool regions, bool keymap) {
    struct eis_device* d = e_eis_seat_new_device(seat); if (!d) return NULL;
    e_eis_device_configure_name(d, name); e_eis_device_configure_type(d, EIS_DEVICE_TYPE_VIRTUAL);
    for (int i = 0; i < ncaps; i++) e_eis_device_configure_capability(d, caps[i]);
    if (regions) eis_regions(d);
    if (keymap && keymap_text && keymap_size) {   /* Aurora's active keymap, as its wl_keyboard gave it */
        int fd = memfd_create("aurora-keymap", MFD_CLOEXEC);
        if (fd >= 0 && write(fd, keymap_text, keymap_size) == (ssize_t)keymap_size) {
            struct eis_keymap* km = e_eis_device_new_keymap(d, EIS_KEYMAP_TYPE_XKB, fd, keymap_size);
            if (km) { e_eis_keymap_add(km); e_eis_keymap_unref(km); }
        }
        if (fd >= 0) close(fd);
    }
    e_eis_device_add(d); e_eis_device_resume(d);
    return d;
}
static int eis_slot(struct cast_session* c, int32_t id, bool create) {
    for (int i = 0; i < 10; i++) if (c->eis_touch[i] == id && c->slot_id[i] >= 0) return i;
    if (!create) return -1;
    for (int i = 0; i < 10; i++) if (c->slot_id[i] < 0) { c->eis_touch[i] = id; return i; }
    return -1;
}
static void eis_process(struct cast_session* c) {
    e_eis_dispatch(c->eis);
    struct eis_event* e; struct input_event out[4];
    while (c->eis && (e = e_eis_get_event(c->eis))) {
        enum eis_event_type type = e_eis_event_get_type(e);
        switch (type) {
        case EIS_EVENT_CLIENT_CONNECT: {
            struct eis_client* client = e_eis_event_get_client(e); const char* name = e_eis_client_get_name(client);
            if (!e_eis_client_is_sender(client)) { note("RemoteDesktop %s: EIS client %s refused (a receiver)", c->path, name ? name : "-"); e_eis_client_disconnect(client); break; }
            e_eis_client_connect(client);
            struct eis_seat* seat = e_eis_client_new_seat(client, "aurora");
            if (seat) {
                if (c->granted & DEVICE_POINTER) { e_eis_seat_configure_capability(seat, EIS_DEVICE_CAP_POINTER); e_eis_seat_configure_capability(seat, EIS_DEVICE_CAP_POINTER_ABSOLUTE);
                                                   e_eis_seat_configure_capability(seat, EIS_DEVICE_CAP_BUTTON); e_eis_seat_configure_capability(seat, EIS_DEVICE_CAP_SCROLL); }
                if (c->granted & DEVICE_KEYBOARD) e_eis_seat_configure_capability(seat, EIS_DEVICE_CAP_KEYBOARD);
                if (c->granted & DEVICE_TOUCHSCREEN) e_eis_seat_configure_capability(seat, EIS_DEVICE_CAP_TOUCH);
                e_eis_seat_add(seat); e_eis_seat_unref(seat);
            }
            note("RemoteDesktop %s: EIS client %s connected (devices=%u)", c->path, name ? name : "-", (unsigned)c->granted);
            break;
        }
        case EIS_EVENT_SEAT_BIND: {
            struct eis_seat* seat = e_eis_event_get_seat(e);
            static const enum eis_device_capability rel[] = {EIS_DEVICE_CAP_POINTER, EIS_DEVICE_CAP_BUTTON, EIS_DEVICE_CAP_SCROLL};
            static const enum eis_device_capability abs_caps[] = {EIS_DEVICE_CAP_POINTER_ABSOLUTE, EIS_DEVICE_CAP_BUTTON, EIS_DEVICE_CAP_SCROLL};
            static const enum eis_device_capability kbd[] = {EIS_DEVICE_CAP_KEYBOARD}, tch[] = {EIS_DEVICE_CAP_TOUCH};
            bool want_rel = e_eis_event_seat_has_capability(e, EIS_DEVICE_CAP_POINTER), want_abs = e_eis_event_seat_has_capability(e, EIS_DEVICE_CAP_POINTER_ABSOLUTE);
            bool want_kbd = e_eis_event_seat_has_capability(e, EIS_DEVICE_CAP_KEYBOARD), want_tch = e_eis_event_seat_has_capability(e, EIS_DEVICE_CAP_TOUCH);
            if (want_rel && !c->d_rel && (c->granted & DEVICE_POINTER)) c->d_rel = eis_device(seat, "Aurora pointer", rel, 3, false, false);
            if (!want_rel) eis_drop(&c->d_rel);
            if (want_abs && !c->d_abs && (c->granted & DEVICE_POINTER)) c->d_abs = eis_device(seat, "Aurora absolute pointer", abs_caps, 3, true, false);
            if (!want_abs) eis_drop(&c->d_abs);
            if (want_kbd && !c->d_kbd && (c->granted & DEVICE_KEYBOARD)) { if (aurora_up()) wl_display_roundtrip(wl); c->d_kbd = eis_device(seat, "Aurora keyboard", kbd, 1, false, true); }
            if (!want_kbd) eis_drop(&c->d_kbd);
            if (want_tch && !c->d_touch && (c->granted & DEVICE_TOUCHSCREEN)) c->d_touch = eis_device(seat, "Aurora touchscreen", tch, 1, true, false);
            if (!want_tch) eis_drop(&c->d_touch);
            note("RemoteDesktop %s: EIS seat bound pointer=%d absolute=%d keyboard=%d touch=%d", c->path, c->d_rel != NULL, c->d_abs != NULL, c->d_kbd != NULL, c->d_touch != NULL);
            break;
        }
        case EIS_EVENT_DEVICE_CLOSED: {
            struct eis_device* d = e_eis_event_get_device(e);
            if (d == c->d_rel) eis_drop(&c->d_rel); else if (d == c->d_abs) eis_drop(&c->d_abs); else if (d == c->d_kbd) eis_drop(&c->d_kbd); else if (d == c->d_touch) eis_drop(&c->d_touch);
            break;
        }
        case EIS_EVENT_CLIENT_DISCONNECT:
            eis_drop(&c->d_rel); eis_drop(&c->d_abs); eis_drop(&c->d_kbd); eis_drop(&c->d_touch);
            note("RemoteDesktop %s: EIS client disconnected", c->path); break;
        case EIS_EVENT_POINTER_MOTION: {
            c->eis_rx += e_eis_event_pointer_get_dx(e); c->eis_ry += e_eis_event_pointer_get_dy(e);
            int64_t x = whole(c->eis_rx), y = whole(c->eis_ry); c->eis_rx -= (double)x; c->eis_ry -= (double)y; int n = 0;
            if (x && x > -100000 && x < 100000) ev(&out[n++], EV_REL, REL_X, (int)x);
            if (y && y > -100000 && y < 100000) ev(&out[n++], EV_REL, REL_Y, (int)y);
            if (n) { rd_write(c, out, n); c->eis_dirty_pointer = true; }
            break;
        }
        case EIS_EVENT_POINTER_MOTION_ABSOLUTE: {
            double x = e_eis_event_pointer_get_absolute_x(e), y = e_eis_event_pointer_get_absolute_y(e);
            if (sane(x) && sane(y)) { rd_pointer_to(c, whole(x), whole(y), false); c->eis_dirty_pointer = true; }
            break;
        }
        case EIS_EVENT_BUTTON_BUTTON: {
            uint32_t b = e_eis_event_button_get_button(e);
            if (b >= BTN_LEFT && b <= BTN_TASK) { ev(&out[0], EV_KEY, b, e_eis_event_button_get_is_press(e) ? 1 : 0); rd_write(c, out, 1); c->eis_dirty_pointer = true; }
            break;
        }
        case EIS_EVENT_SCROLL_DELTA: {   /* pixels: 10 per wheel step, as NotifyPointerAxis */
            double dy = e_eis_event_scroll_get_dy(e); if (!sane(dy)) break;
            c->eis_wheel += dy / 10.0; int64_t steps = whole(c->eis_wheel); c->eis_wheel -= (double)steps;
            if (steps) { ev(&out[0], EV_REL, REL_WHEEL, (int)-steps); rd_write(c, out, 1); c->eis_dirty_pointer = true; }
            break;
        }
        case EIS_EVENT_SCROLL_DISCRETE: {   /* 120 per detent */
            int32_t v = e_eis_event_scroll_get_discrete_dy(e), h = e_eis_event_scroll_get_discrete_dx(e); int n = 0;
            if (v / 120) ev(&out[n++], EV_REL, REL_WHEEL, -(v / 120));
            if (h / 120) ev(&out[n++], EV_REL, REL_HWHEEL, h / 120);
            if (n) { rd_write(c, out, n); c->eis_dirty_pointer = true; }
            break;
        }
        case EIS_EVENT_KEYBOARD_KEY: {
            uint32_t key = e_eis_event_keyboard_get_key(e);
            if (key >= 1 && key <= 0xFF) { ev(&out[0], EV_KEY, key, e_eis_event_keyboard_get_key_is_press(e) ? 1 : 0); rd_write(c, out, 1); c->eis_dirty_pointer = true; }
            break;
        }
        case EIS_EVENT_TOUCH_DOWN: case EIS_EVENT_TOUCH_MOTION: case EIS_EVENT_TOUCH_UP: {
            if (c->touch < 0) break;
            int32_t id = (int32_t)e_eis_event_touch_get_id(e); int slot = eis_slot(c, id, type == EIS_EVENT_TOUCH_DOWN);
            if (slot < 0 || (type == EIS_EVENT_TOUCH_DOWN && c->slot_id[slot] >= 0)) break;
            double x = type == EIS_EVENT_TOUCH_UP ? 0 : e_eis_event_touch_get_x(e), y = type == EIS_EVENT_TOUCH_UP ? 0 : e_eis_event_touch_get_y(e);
            if (!sane(x) || !sane(y)) break;
            rd_touch(c, type == EIS_EVENT_TOUCH_DOWN ? 0 : type == EIS_EVENT_TOUCH_MOTION ? 1 : 2, (unsigned)slot, whole(x), whole(y), false);
            c->eis_dirty_touch = true; break;
        }
        case EIS_EVENT_FRAME:
            if (c->eis_dirty_pointer) { ev(&out[0], EV_SYN, SYN_REPORT, 0); rd_write(c, out, 1); c->eis_dirty_pointer = false; }
            if (c->eis_dirty_touch && c->touch >= 0) { ev(&out[0], EV_SYN, SYN_REPORT, 0); if (write(c->touch, out, sizeof(out[0])) < 0) {} c->eis_dirty_touch = false; }
            break;
        default: break;
        }
        e_eis_event_unref(e);
    }
}
static DBusHandlerResult connect_to_eis(DBusMessage* m) {   /* (o session_handle, s app_id, a{sv} options) -> (h fd) */
    DBusMessageIter it; const char* path = NULL; const char* app = NULL;
    if (!dbus_message_iter_init(m, &it) || !take(&it, DBUS_TYPE_OBJECT_PATH, &path) || !take(&it, DBUS_TYPE_STRING, &app) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_ARRAY)
        return fail(m, "ConnectToEIS: (o s a{sv}) expected");
    struct cast_session* c = session_at(path); const char* sender = dbus_message_get_sender(m);
    if (!c || !c->remote || !c->started) return error_reply(m, "org.freedesktop.DBus.Error.AccessDenied", "no started remote desktop session");
    if (!sender || strcmp(sender, c->creator)) { note("ConnectToEIS %s from %s refused (not the session's portal)", c->path, sender ? sender : "-"); return error_reply(m, "org.freedesktop.DBus.Error.AccessDenied", "not the session's portal"); }
    if (!eis_load()) return error_reply(m, "org.freedesktop.DBus.Error.NotSupported", "libeis is not installed (media_install.py remotedesktop)");
    if (!c->eis) {
        c->eis = e_eis_new(c);
        if (!c->eis || e_eis_setup_backend_fd(c->eis)) { if (c->eis) e_eis_unref(c->eis); c->eis = NULL; return error_reply(m, "org.freedesktop.DBus.Error.Failed", "the EIS server could not start"); }
        aurora_up(); if (wl) wl_display_roundtrip(wl);   /* the displays (regions) and the keymap */
    }
    int fd = e_eis_backend_fd_add_client(c->eis);
    if (fd < 0) return error_reply(m, "org.freedesktop.DBus.Error.Failed", "no EIS client socket");
    DBusMessage* r = dbus_message_new_method_return(m);
    if (!r || !dbus_message_append_args(r, DBUS_TYPE_UNIX_FD, &fd, DBUS_TYPE_INVALID)) { if (r) dbus_message_unref(r); close(fd); return error_reply(m, "org.freedesktop.DBus.Error.Failed", "cannot pass the EIS socket"); }
    dbus_connection_send(bus, r, NULL); dbus_message_unref(r); close(fd);
    note("ConnectToEIS %s app=%s: EIS socket passed (devices=%u)", c->path, app && app[0] ? app : "-", (unsigned)c->granted);
    return DBUS_HANDLER_RESULT_HANDLED;
}
/* Aurora's menu-bar indicator stops a remote session by writing LED_MISC into its device (aurora_remote.c) */
static void rd_owner_read(struct cast_session* c, int fd) {
    struct input_event e[16]; ssize_t n; bool stop = false;
    while ((n = read(fd, e, sizeof(e))) > 0) for (ssize_t i = 0; i < n / (ssize_t)sizeof(*e); i++) if (e[i].type == EV_LED && e[i].code == LED_MISC && e[i].value) stop = true;
    if (stop) { note("RemoteDesktop %s: stopped from Aurora's menu bar", c->path); session_closed(c, true); }
}

/* ---- the event loop ---- */
static void frames_tick(void) {
    uint64_t now = now_ns();
    for (int i = 0; i < MAX_SESSIONS; i++) {
        struct cast_session* c = &sessions[i]; if (!c->used) continue;
        bool ended = false;
        for (int k = 0; k < c->nstreams; k++) {
            struct stream* s = c->streams[k];
            if (s->stopped) { ended = true; break; }
            if (s->constraints && !s->pw) {
                if (!(s->shm_xrgb || s->shm_argb) || s->w <= 0 || s->h <= 0 || !stream_publish(s)) { ended = true; break; }
            }
            if (!s->streaming || !s->negotiated || s->frame || s->w != s->nw || s->h != s->nh || now < s->due) continue;
            struct pw_buffer* b = s->held ? s->held : p_pw_stream_dequeue_buffer(s->pw); s->held = NULL;
            if (!b) continue;
            struct pwbuf* pb = b->user_data; if (!pb || !pb->wl) { p_pw_stream_queue_buffer(s->pw, b); continue; }
            s->frame_buf = b; s->frame = ext_image_copy_capture_session_v1_create_frame(s->session);
            ext_image_copy_capture_frame_v1_add_listener(s->frame, &fr_listener, s);
            ext_image_copy_capture_frame_v1_attach_buffer(s->frame, pb->wl);
            ext_image_copy_capture_frame_v1_damage_buffer(s->frame, 0, 0, s->nw, s->nh);   /* the buffer may hold an old frame */
            ext_image_copy_capture_frame_v1_capture(s->frame);
        }
        if (ended) { note("session %s: a source ended", c->path); session_closed(c, true); continue; }
        if (c->start_call && c->nstreams) {   /* Start answers once every stream has its PipeWire node */
            bool all = true; for (int k = 0; k < c->nstreams; k++) all &= c->streams[k]->node != 0 && c->streams[k]->node != SPA_ID_INVALID;
            if (all) start_reply(c, 0);
            else if (now > c->start_deadline) { note("Start %s: PipeWire did not publish the streams in time", c->path); session_closed(c, false); }
        }
    }
    if (wl) wl_display_flush(wl);
}
int screencast_pollfds(struct pollfd* fds, int capacity) {
    int n = 0;
    if (wl && n < capacity) { wl_display_flush(wl); fds[n++] = (struct pollfd){wl_display_get_fd(wl), POLLIN, 0}; }
    if (pw_ready && n < capacity) fds[n++] = (struct pollfd){pw_loop_get_fd(pw_main), POLLIN, 0};
    for (int i = 0; i < MAX_SESSIONS && n < capacity; i++) if (sessions[i].used && sessions[i].pipe >= 0) fds[n++] = (struct pollfd){sessions[i].pipe, POLLIN, 0};
    for (int i = 0; i < MAX_SESSIONS; i++) if (sessions[i].used) {   /* desk3b: EIS servers, the remote devices' stop channel */
        if (sessions[i].eis && n < capacity) fds[n++] = (struct pollfd){e_eis_get_fd(sessions[i].eis), POLLIN, 0};
        if (sessions[i].uinput >= 0 && n < capacity) fds[n++] = (struct pollfd){sessions[i].uinput, POLLIN, 0};
        if (sessions[i].touch >= 0 && n < capacity) fds[n++] = (struct pollfd){sessions[i].touch, POLLIN, 0};
    }
    return n;
}
void screencast_dispatch(const struct pollfd* fds, int n) {
    for (int i = 0; i < n; i++) {
        if (!fds[i].revents) continue;
        if (wl && fds[i].fd == wl_display_get_fd(wl)) { if (wl_display_dispatch(wl) < 0) note("Aurora connection error %d", wl_display_get_error(wl)); continue; }
        if (pw_ready && fds[i].fd == pw_loop_get_fd(pw_main)) { pw_loop_iterate(pw_main, 0); continue; }
        for (int k = 0; k < MAX_SESSIONS; k++) if (sessions[k].used && sessions[k].pipe == fds[i].fd) picker_read(&sessions[k]);
        for (int k = 0; k < MAX_SESSIONS; k++) {
            struct cast_session* c = &sessions[k]; if (!c->used) continue;
            if (c->eis && fds[i].fd == e_eis_get_fd(c->eis)) eis_process(c);
            else if (c->uinput >= 0 && fds[i].fd == c->uinput) rd_owner_read(c, c->uinput);
            else if (c->touch >= 0 && fds[i].fd == c->touch) rd_owner_read(c, c->touch);
        }
    }
    if (wl) wl_display_dispatch_pending(wl);
    if (pw_ready) pw_loop_iterate(pw_main, 0);
    if (wl && wl_display_get_error(wl)) {   /* Aurora went away: every session ends */
        for (int i = 0; i < MAX_SESSIONS; i++) if (sessions[i].used) session_closed(&sessions[i], true);
    }
    frames_tick();
}
int screencast_timeout(int timeout) {
    uint64_t now = now_ns(); bool active = false; uint64_t next = UINT64_MAX;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        struct cast_session* c = &sessions[i]; if (!c->used) continue;
        if (c->start_call && c->nstreams) active = true;
        for (int k = 0; k < c->nstreams; k++) { struct stream* s = c->streams[k]; if (s->streaming && !s->frame && s->due < next) next = s->due; if (!s->pw) active = true; }
    }
    if (active) return timeout < 0 || timeout > 20 ? 20 : timeout;
    if (next == UINT64_MAX) return timeout;
    int wait = next <= now ? 1 : (int)((next - now) / 1000000ull) + 1;
    if (wait > 20) wait = 20;   /* a consumer that had no free buffer: look again soon */
    return timeout < 0 || wait < timeout ? wait : timeout;
}
void screencast_init(DBusConnection* connection) {
    bus = connection;
    for (int i = 0; i < MAX_SESSIONS; i++) { sessions[i].pipe = -1; sessions[i].uinput = -1; sessions[i].touch = -1; }
}
