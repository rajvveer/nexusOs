/* Screen capture protocols of Aurora: ext-foreign-toplevel-list-v1, ext-image-capture-source-v1 and
 * ext-image-copy-capture-v1 (see aurora_screencopy.h for who may use them).
 *
 * Output sessions copy the display's composed picture (the output canvas desktop.c presents: physical pixels, the
 * active session's windows only, a locked screen shows the lock screen) after a present that damaged it; the damage
 * of every present is accumulated per session and reported with the frame. Toplevel sessions render the window's
 * surface tree at its logical size (aurora_host_thumbnail at 1:1) after the window committed new content (also while it
 * is covered, minimized or on another workspace). A frame whose buffer is not a wl_shm XRGB8888/ARGB8888 buffer of the
 * session's size fails with buffer_constraints; a source that disappears (display unplugged, window closed) stops its
 * sessions; the menu-bar indicator stops every session. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <limits.h>
#include <sys/stat.h>
#include <pwd.h>
#include <wayland-server.h>
#include "ext-foreign-toplevel-list-v1-server-protocol.h"
#include "ext-image-capture-source-v1-server-protocol.h"
#include "ext-image-copy-capture-v1-server-protocol.h"
#include "aurora_conf.h"
#include "aurora_screencopy.h"
#include "aurora_outputs.h"
#include "aurora_protocols.h"
#include "aurora_wm.h"
#include "aurora_session.h"
#include "aurora_power.h"
#include "aurora_lock.h"
#include "aurora_control.h"
#include "../../kernel/menubar.h"
#include "../../kernel/macui.h"

#define DAMAGE_RECTS 16
#define MAX_TOPLEVELS 256
#define INDICATOR_MS 1000      /* a session older than this shows the indicator (single screenshots do not) */

struct rects16 { int n; bool full; int32_t r[DAMAGE_RECTS][4]; };
struct toplevel {                         /* one window as the toplevel list knows it */
    struct wl_list link, handles;
    struct aurora_window* w;
    char id[40], title[128], app_id[96];
    bool content;                         /* committed since the last capture pass */
};
struct handle { struct wl_list link; struct wl_resource* resource; struct toplevel* t; };
struct list_client { struct wl_list link; struct wl_resource* resource; bool stopped; };
enum source_kind { SOURCE_OUTPUT, SOURCE_TOPLEVEL };
struct source { enum source_kind kind; char output[32]; struct toplevel* t; struct wl_list link; struct wl_resource* resource; };
struct frame;
struct session {
    struct wl_list link; struct wl_resource* resource; struct wl_client* client;
    enum source_kind kind; char output[32]; struct toplevel* t;
    bool cursors, stopped, sent_constraints, never;   /* never: no frame captured yet (the first is immediate) */
    int w, h;                                         /* buffer constraints sent */
    struct rects16 damage;                            /* since the last captured frame (buffer coordinates) */
    struct frame* frame;
    uint32_t* scratch; size_t scratch_size;           /* toplevel rendering */
    uint64_t created_ms, frames;
    bool cursor_session, got_session; int cursor_x, cursor_y; bool cursor_in; struct wl_resource* cursor_resource;
};
struct frame {
    struct wl_resource* resource; struct session* s;
    struct wl_resource* buffer; struct wl_listener buffer_gone;
    struct rects16 damage; bool captured, pending;
};

static struct wl_display* display;
static struct wl_global *list_global, *output_source_global, *toplevel_source_global, *copy_global;
static struct wl_list toplevels, lists, sessions, sources;
static uint64_t next_id = 1;
static int toplevel_count;
static bool indicator_shown;
static struct wl_event_source *indicator_timer_source, *content_idle;
static void indicator_check(void);
static void indicator_arm(void);

static uint64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }

/* ---- who may capture ---- */
struct trust { struct wl_client* client; bool allowed; struct wl_listener gone; };
static struct trust trust_cache[64];
static void trust_gone(struct wl_listener* l, void* data) { (void)data; struct trust* t = wl_container_of(l, t, gone); wl_list_remove(&t->gone.link); t->client = NULL; }
static bool environ_clean(pid_t pid) {
    char path[64], buf[65536]; snprintf(path, sizeof(path), "/proc/%ld/environ", (long)pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return false;
    size_t used = 0; ssize_t n;
    while (used < sizeof(buf) - 1 && (n = read(fd, buf + used, sizeof(buf) - 1 - used)) > 0) used += (size_t)n;
    close(fd); if (used >= sizeof(buf) - 1) return false;   /* an environment this large is not ours to trust */
    buf[used] = 0;
    for (size_t i = 0; i < used; i += strlen(buf + i) + 1)
        if (!strncmp(buf + i, "LD_PRELOAD=", 11) || !strncmp(buf + i, "LD_LIBRARY_PATH=", 16) || !strncmp(buf + i, "LD_AUDIT=", 9)) return false;
    return true;
}
/* allow=/absolute/path lines of ~/.aurora/screen-capture.conf (System Settings > Privacy > Screen Recording) */
static bool user_allowed(const char* exe, uid_t uid) {
    struct passwd pw, *found = NULL; char pwbuf[2048], path[PATH_MAX], line[PATH_MAX + 16];
    const char* home = !getpwuid_r(uid, &pw, pwbuf, sizeof(pwbuf), &found) && found && found->pw_dir ? found->pw_dir : getenv("HOME");
    if (!home || home[0] != '/' || (size_t)snprintf(path, sizeof(path), "%s/%s", home, AURORA_CAPTURE_CONF) >= sizeof(path)) return false;
    FILE* f = aurora_conf_read(path); if (!f) return false;
    bool allowed = false;
    while (!allowed && fgets(line, sizeof(line), f)) {
        size_t n = strlen(line); while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (!strncmp(line, "allow=", 6) && line[6] == '/' && !strcmp(line + 6, exe)) allowed = true;
    }
    fclose(f); return allowed;
}
static bool decide(struct wl_client* c) {
    pid_t pid; uid_t uid; gid_t gid; wl_client_get_credentials(c, &pid, &uid, &gid);
    if (pid <= 0 || (uid != getuid() && uid != 0) || !aurora_session_client_visible(c)) return false;
    char link[64], exe[PATH_MAX]; snprintf(link, sizeof(link), "/proc/%ld/exe", (long)pid);
    ssize_t n = readlink(link, exe, sizeof(exe) - 1); if (n <= 0) return false; exe[n] = 0;
    bool builtin = !strcmp(exe, "/bin/aurora-app") || !strcmp(exe, "/usr/bin/aurora-app") || !strcmp(exe, "/usr/libexec/xdg-desktop-portal-aurora");
    bool ok = (builtin || user_allowed(exe, uid)) && environ_clean(pid);
    printf("[64] AURORA CAPTURE CLIENT pid=%ld exe=%s %s\n", (long)pid, exe, ok ? "allowed" : "refused"); fflush(stdout);
    return ok;
}
static bool trusted(const struct wl_client* client) {
    struct wl_client* c = (struct wl_client*)client;
    for (unsigned i = 0; i < sizeof(trust_cache) / sizeof(*trust_cache); i++) if (trust_cache[i].client == c) return trust_cache[i].allowed;
    bool ok = decide(c);
    for (unsigned i = 0; i < sizeof(trust_cache) / sizeof(*trust_cache); i++) if (!trust_cache[i].client) {
        trust_cache[i].client = c; trust_cache[i].allowed = ok; trust_cache[i].gone.notify = trust_gone;
        wl_client_add_destroy_listener(c, &trust_cache[i].gone); break;
    }
    return ok;
}
bool aurora_screencopy_global_visible(const struct wl_client* client, const struct wl_global* global) {
    if (!global || (global != list_global && global != output_source_global && global != toplevel_source_global && global != copy_global)) return true;
    return trusted(client);
}

/* ---- damage ---- */
static void rects_add(struct rects16* d, int32_t x, int32_t y, int32_t w, int32_t h, int bw, int bh) {
    if (d->full || w <= 0 || h <= 0) return;
    int64_t x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y, x1 = (int64_t)x + w > bw ? bw : (int64_t)x + w, y1 = (int64_t)y + h > bh ? bh : (int64_t)y + h;
    if (x1 <= x0 || y1 <= y0) return;
    if (d->n == DAMAGE_RECTS) {   /* collapse into the bounding box */
        int64_t l = x0, t = y0, r = x1, b = y1;
        for (int i = 0; i < d->n; i++) { if (d->r[i][0] < l) l = d->r[i][0]; if (d->r[i][1] < t) t = d->r[i][1];
            if (d->r[i][0] + d->r[i][2] > r) r = d->r[i][0] + d->r[i][2]; if (d->r[i][1] + d->r[i][3] > b) b = d->r[i][1] + d->r[i][3]; }
        d->n = 1; d->r[0][0] = (int32_t)l; d->r[0][1] = (int32_t)t; d->r[0][2] = (int32_t)(r - l); d->r[0][3] = (int32_t)(b - t); return;
    }
    d->r[d->n][0] = (int32_t)x0; d->r[d->n][1] = (int32_t)y0; d->r[d->n][2] = (int32_t)(x1 - x0); d->r[d->n][3] = (int32_t)(y1 - y0); d->n++;
}
static bool rects_empty(const struct rects16* d) { return !d->full && !d->n; }

/* ---- the toplevel list ---- */
static struct toplevel* toplevel_of(struct aurora_window* w) { struct toplevel* t; wl_list_for_each(t, &toplevels, link) if (t->w == w) return t; return NULL; }
static void handle_destroy_request(struct wl_client* c, struct wl_resource* r) { (void)c; wl_resource_destroy(r); }
static const struct ext_foreign_toplevel_handle_v1_interface handle_interface = {.destroy = handle_destroy_request};
static void handle_resource_gone(struct wl_resource* r) { struct handle* h = wl_resource_get_user_data(r); if (!h) return; wl_list_remove(&h->link); free(h); }
static void send_details(struct wl_resource* r, struct toplevel* t) {
    ext_foreign_toplevel_handle_v1_send_identifier(r, t->id); ext_foreign_toplevel_handle_v1_send_title(r, t->title);
    ext_foreign_toplevel_handle_v1_send_app_id(r, t->app_id); ext_foreign_toplevel_handle_v1_send_done(r);
}
static void announce(struct list_client* l, struct toplevel* t) {
    if (l->stopped) return;
    struct wl_resource* r = wl_resource_create(wl_resource_get_client(l->resource), &ext_foreign_toplevel_handle_v1_interface, wl_resource_get_version(l->resource), 0);
    struct handle* h = r ? calloc(1, sizeof(*h)) : NULL;
    if (!h) { if (r) wl_resource_destroy(r); wl_client_post_no_memory(wl_resource_get_client(l->resource)); return; }
    h->resource = r; h->t = t; wl_list_insert(t->handles.prev, &h->link);
    wl_resource_set_implementation(r, &handle_interface, h, handle_resource_gone);
    ext_foreign_toplevel_list_v1_send_toplevel(l->resource, r); send_details(r, t);
}
static void session_stop(struct session* s);
static void toplevel_remove(struct toplevel* t) {
    struct handle *h, *hn;
    wl_list_for_each_safe(h, hn, &t->handles, link) { ext_foreign_toplevel_handle_v1_send_closed(h->resource); h->t = NULL; wl_list_remove(&h->link); wl_list_init(&h->link); }
    struct session* s; wl_list_for_each(s, &sessions, link) if (s->t == t) { s->t = NULL; session_stop(s); }
    struct source* src; wl_list_for_each(src, &sources, link) if (src->t == t) src->t = NULL;
    wl_list_remove(&t->link); toplevel_count--; free(t);
}
/* The window list as desktop.c has it now (active session, every workspace, minimized ones too). */
static void toplevels_sync(void) {
    struct aurora_window* list[MAX_TOPLEVELS]; int n = aurora_host_windows(list, MAX_TOPLEVELS);
    struct toplevel *t, *tn;
    wl_list_for_each_safe(t, tn, &toplevels, link) {   /* parked (another session's) windows leave the list */
        bool present = false; for (int i = 0; i < n && !present; i++) present = list[i] == t->w;
        if (!present) toplevel_remove(t);
    }
    for (int i = n - 1; i >= 0; i--) {
        struct aurora_window_info info; aurora_host_window_info(list[i], &info);
        const char* title = info.title ? info.title : ""; const char* app = info.app_id ? info.app_id : "";
        t = toplevel_of(list[i]);
        if (!t) {
            if (toplevel_count >= MAX_TOPLEVELS || !(t = calloc(1, sizeof(*t)))) continue;
            t->w = list[i]; wl_list_init(&t->handles); snprintf(t->id, sizeof(t->id), "aurora-window-%llu", (unsigned long long)next_id++);
            snprintf(t->title, sizeof(t->title), "%s", title); snprintf(t->app_id, sizeof(t->app_id), "%s", app);
            wl_list_insert(toplevels.prev, &t->link); toplevel_count++;
            struct list_client* l; wl_list_for_each(l, &lists, link) announce(l, t);
            continue;
        }
        bool changed_title = strncmp(t->title, title, sizeof(t->title) - 1) != 0, changed_app = strncmp(t->app_id, app, sizeof(t->app_id) - 1) != 0;
        if (!changed_title && !changed_app) continue;
        snprintf(t->title, sizeof(t->title), "%s", title); snprintf(t->app_id, sizeof(t->app_id), "%s", app);
        struct handle* h; wl_list_for_each(h, &t->handles, link) {
            if (changed_title) ext_foreign_toplevel_handle_v1_send_title(h->resource, t->title);
            if (changed_app) ext_foreign_toplevel_handle_v1_send_app_id(h->resource, t->app_id);
            ext_foreign_toplevel_handle_v1_send_done(h->resource);
        }
    }
}
static void list_stop(struct wl_client* c, struct wl_resource* r) {
    (void)c; struct list_client* l = wl_resource_get_user_data(r);
    if (!l->stopped) { l->stopped = true; ext_foreign_toplevel_list_v1_send_finished(r); }
}
static void list_destroy_request(struct wl_client* c, struct wl_resource* r) { (void)c; wl_resource_destroy(r); }
static const struct ext_foreign_toplevel_list_v1_interface list_interface = {.stop = list_stop, .destroy = list_destroy_request};
static void list_gone(struct wl_resource* r) { struct list_client* l = wl_resource_get_user_data(r); wl_list_remove(&l->link); free(l); }
static void bind_list(struct wl_client* c, void* data, uint32_t version, uint32_t id) {
    (void)data; struct wl_resource* r = wl_resource_create(c, &ext_foreign_toplevel_list_v1_interface, (int)version, id);
    struct list_client* l = r ? calloc(1, sizeof(*l)) : NULL;
    if (!l) { if (r) wl_resource_destroy(r); wl_client_post_no_memory(c); return; }
    l->resource = r; wl_list_insert(&lists, &l->link); wl_resource_set_implementation(r, &list_interface, l, list_gone);
    toplevels_sync(); struct toplevel* t; wl_list_for_each(t, &toplevels, link) announce(l, t);
}

/* ---- capture sources ---- */
static void source_destroy_request(struct wl_client* c, struct wl_resource* r) { (void)c; wl_resource_destroy(r); }
static const struct ext_image_capture_source_v1_interface source_interface = {.destroy = source_destroy_request};
static void source_gone(struct wl_resource* r) { struct source* s = wl_resource_get_user_data(r); wl_list_remove(&s->link); free(s); }
static struct source* new_source(struct wl_client* c, struct wl_resource* manager, uint32_t id) {
    struct wl_resource* r = wl_resource_create(c, &ext_image_capture_source_v1_interface, wl_resource_get_version(manager), id);
    struct source* s = r ? calloc(1, sizeof(*s)) : NULL;
    if (!s) { if (r) wl_resource_destroy(r); wl_client_post_no_memory(c); return NULL; }
    s->resource = r; wl_list_insert(&sources, &s->link); wl_resource_set_implementation(r, &source_interface, s, source_gone); return s;
}
static void output_source(struct wl_client* c, struct wl_resource* manager, uint32_t id, struct wl_resource* output) {
    struct source* s = new_source(c, manager, id); if (!s) return;
    s->kind = SOURCE_OUTPUT; int32_t x, y, w, h; char name[128] = "", description[128] = "";
    if (!aurora_host_output_info(output, &x, &y, &w, &h, name, description, sizeof(name))) s->output[0] = 0;   /* gone: sessions stop at once */
    else snprintf(s->output, sizeof(s->output), "%s", name);
}
static void toplevel_source(struct wl_client* c, struct wl_resource* manager, uint32_t id, struct wl_resource* handle) {
    struct source* s = new_source(c, manager, id); if (!s) return;
    struct handle* h = wl_resource_get_user_data(handle); s->kind = SOURCE_TOPLEVEL; s->t = h ? h->t : NULL;
}
static void manager_destroy_request(struct wl_client* c, struct wl_resource* r) { (void)c; wl_resource_destroy(r); }
static const struct ext_output_image_capture_source_manager_v1_interface output_manager_interface = {.create_source = output_source, .destroy = manager_destroy_request};
static const struct ext_foreign_toplevel_image_capture_source_manager_v1_interface toplevel_manager_interface = {.create_source = toplevel_source, .destroy = manager_destroy_request};
static void bind_output_sources(struct wl_client* c, void* data, uint32_t version, uint32_t id) {
    (void)data; struct wl_resource* r = wl_resource_create(c, &ext_output_image_capture_source_manager_v1_interface, (int)version, id);
    if (!r) { wl_client_post_no_memory(c); return; } wl_resource_set_implementation(r, &output_manager_interface, NULL, NULL);
}
static void bind_toplevel_sources(struct wl_client* c, void* data, uint32_t version, uint32_t id) {
    (void)data; struct wl_resource* r = wl_resource_create(c, &ext_foreign_toplevel_image_capture_source_manager_v1_interface, (int)version, id);
    if (!r) { wl_client_post_no_memory(c); return; } wl_resource_set_implementation(r, &toplevel_manager_interface, NULL, NULL);
}

/* ---- sessions ---- */
/* The output a session shows and whose canvas holds its picture (a mirror shows its source's canvas). */
static struct aurora_output* session_output(const struct session* s, struct aurora_output** canvas_owner) {
    for (int i = 0; i < AURORA_OUTPUTS; i++) {
        struct aurora_output* o = aurora_output_slot(i);
        if (!o || !o->enabled || strcmp(o->name, s->output)) continue;
        struct aurora_output* owner = o->mirror >= 0 ? aurora_output_slot(o->mirror) : o;
        if (!owner || !owner->canvas || owner->mode_w <= 0 || owner->mode_h <= 0) return NULL;
        if (canvas_owner) *canvas_owner = owner;
        return o;
    }
    return NULL;
}
static bool session_size(const struct session* s, int* w, int* h) {
    if (s->kind == SOURCE_OUTPUT) { struct aurora_output* owner; if (!session_output(s, &owner)) return false; *w = owner->mode_w; *h = owner->mode_h; return true; }
    if (!s->t) return false;
    struct aurora_window_info info; aurora_host_window_info(s->t->w, &info);
    if (info.w <= 0 || info.h <= 0 || info.w > 8192 || info.h > 8192) return false;
    *w = info.w; *h = info.h; return true;
}
static void frame_fail(struct frame* f, uint32_t reason) {
    if (!f || f->resource == NULL) return;
    if (f->buffer) { wl_list_remove(&f->buffer_gone.link); f->buffer = NULL; }
    f->pending = false; ext_image_copy_capture_frame_v1_send_failed(f->resource, reason);   /* stays the session's frame until destroyed */
}
static void send_constraints(struct session* s) {
    int w, h; if (!session_size(s, &w, &h)) { session_stop(s); return; }
    if (s->sent_constraints && w == s->w && h == s->h) return;
    s->w = w; s->h = h; s->sent_constraints = true; s->damage.full = true;
    ext_image_copy_capture_session_v1_send_buffer_size(s->resource, (uint32_t)w, (uint32_t)h);
    ext_image_copy_capture_session_v1_send_shm_format(s->resource, WL_SHM_FORMAT_XRGB8888);
    ext_image_copy_capture_session_v1_send_shm_format(s->resource, WL_SHM_FORMAT_ARGB8888);
    ext_image_copy_capture_session_v1_send_done(s->resource);
    if (s->frame && s->frame->pending) frame_fail(s->frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS);
}
static void session_stop(struct session* s) {
    if (s->stopped) return;
    s->stopped = true;
    if (s->frame && s->frame->pending) frame_fail(s->frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED);
    if (s->resource) ext_image_copy_capture_session_v1_send_stopped(s->resource);
    printf("[64] AURORA CAPTURE STOPPED %s %s\n", s->kind == SOURCE_OUTPUT ? "output" : "window", s->kind == SOURCE_OUTPUT ? s->output : (s->t ? s->t->id : "-")); fflush(stdout);
}
/* Copy the source into the frame's buffer and complete it. */
static void frame_copy(struct session* s, struct frame* f) {
    struct wl_shm_buffer* shm = wl_shm_buffer_get(f->buffer);
    int w, h; bool sized = session_size(s, &w, &h);
    if (!shm || !sized || w != s->w || h != s->h || wl_shm_buffer_get_width(shm) != w || wl_shm_buffer_get_height(shm) != h ||
        (wl_shm_buffer_get_format(shm) != WL_SHM_FORMAT_XRGB8888 && wl_shm_buffer_get_format(shm) != WL_SHM_FORMAT_ARGB8888) ||
        wl_shm_buffer_get_stride(shm) < w * 4) {
        if (!sized) { session_stop(s); return; }
        send_constraints(s); if (f->pending) frame_fail(f, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS); return;
    }
    const uint32_t* src; size_t src_pitch; struct aurora_output* owner = NULL; struct aurora_output* shown = NULL;
    if (s->kind == SOURCE_OUTPUT) {
        shown = session_output(s, &owner); if (!shown) { session_stop(s); return; }
        src = owner->canvas; src_pitch = (size_t)owner->mode_w;
    } else {
        size_t need = (size_t)w * (size_t)h * 4;
        if (need > s->scratch_size) { uint32_t* grown = realloc(s->scratch, need); if (!grown) { frame_fail(f, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN); return; } s->scratch = grown; s->scratch_size = need; }
        if (!aurora_host_thumbnail(s->t->w, s->scratch, w, h)) { frame_fail(f, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN); return; }
        src = s->scratch; src_pitch = (size_t)w;
    }
    /* What to copy: the damage since this session's last frame plus what the client says is stale in this buffer. */
    struct rects16 copy = s->damage;
    if (s->never) copy.full = true;
    for (int i = 0; i < f->damage.n && !copy.full; i++) rects_add(&copy, f->damage.r[i][0], f->damage.r[i][1], f->damage.r[i][2], f->damage.r[i][3], w, h);
    if (f->damage.full) copy.full = true;
    if (s->cursors && s->kind == SOURCE_OUTPUT) copy.full = true;   /* the pointer is painted into the copy: the whole frame is fresh */
    int32_t stride = wl_shm_buffer_get_stride(shm); bool alpha = wl_shm_buffer_get_format(shm) == WL_SHM_FORMAT_ARGB8888;
    wl_shm_buffer_begin_access(shm);
    uint8_t* dst = wl_shm_buffer_get_data(shm);
    int count = copy.full ? 1 : copy.n;
    for (int i = 0; i < count; i++) {
        int32_t x = copy.full ? 0 : copy.r[i][0], y = copy.full ? 0 : copy.r[i][1], cw = copy.full ? w : copy.r[i][2], ch = copy.full ? h : copy.r[i][3];
        for (int32_t row = y; row < y + ch; row++) {
            uint32_t* out = (uint32_t*)(dst + (size_t)row * (size_t)stride) + x; const uint32_t* in = src + (size_t)row * src_pitch + x;
            if (alpha) for (int32_t k = 0; k < cw; k++) out[k] = in[k] | 0xFF000000u;
            else memcpy(out, in, (size_t)cw * 4);
        }
    }
    if (s->cursors && shown && stride == w * 4) aurora_host_cursor_paint(owner, (uint32_t*)dst, w, h, w);
    wl_shm_buffer_end_access(shm);
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    ext_image_copy_capture_frame_v1_send_transform(f->resource, WL_OUTPUT_TRANSFORM_NORMAL);
    if (s->damage.full || s->never) ext_image_copy_capture_frame_v1_send_damage(f->resource, 0, 0, w, h);
    else for (int i = 0; i < s->damage.n; i++) ext_image_copy_capture_frame_v1_send_damage(f->resource, s->damage.r[i][0], s->damage.r[i][1], s->damage.r[i][2], s->damage.r[i][3]);
    ext_image_copy_capture_frame_v1_send_presentation_time(f->resource, (uint32_t)((uint64_t)ts.tv_sec >> 32), (uint32_t)ts.tv_sec, (uint32_t)ts.tv_nsec);
    ext_image_copy_capture_frame_v1_send_ready(f->resource);
    wl_list_remove(&f->buffer_gone.link); f->buffer = NULL; f->pending = false;
    s->damage = (struct rects16){0}; s->never = false; s->frames++;
    if (s->frames == 1 || s->frames % 300 == 0) { printf("[64] AURORA CAPTURE FRAME %s %s %dx%d frames=%llu\n", s->kind == SOURCE_OUTPUT ? "output" : "window", s->kind == SOURCE_OUTPUT ? s->output : s->t->id, w, h, (unsigned long long)s->frames); fflush(stdout); }
}
static void frame_buffer_gone(struct wl_listener* l, void* data) {
    (void)data; struct frame* f = wl_container_of(l, f, buffer_gone); wl_list_remove(&f->buffer_gone.link); f->buffer = NULL;
    if (f->pending) frame_fail(f, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
}
static void frame_destroy_request(struct wl_client* c, struct wl_resource* r) { (void)c; wl_resource_destroy(r); }
static void frame_attach(struct wl_client* c, struct wl_resource* r, struct wl_resource* buffer) {
    (void)c; struct frame* f = wl_resource_get_user_data(r);
    if (f->captured) { wl_resource_post_error(r, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_ALREADY_CAPTURED, "attach_buffer after capture"); return; }
    if (f->buffer) wl_list_remove(&f->buffer_gone.link);
    f->buffer = buffer; f->buffer_gone.notify = frame_buffer_gone; wl_resource_add_destroy_listener(buffer, &f->buffer_gone);
}
static void frame_damage(struct wl_client* c, struct wl_resource* r, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)c; struct frame* f = wl_resource_get_user_data(r);
    if (f->captured) { wl_resource_post_error(r, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_ALREADY_CAPTURED, "damage_buffer after capture"); return; }
    if (x < 0 || y < 0 || w <= 0 || h <= 0) { wl_resource_post_error(r, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_INVALID_BUFFER_DAMAGE, "invalid buffer damage"); return; }
    rects_add(&f->damage, x, y, w, h, INT32_MAX, INT32_MAX);
}
static void frame_capture(struct wl_client* c, struct wl_resource* r) {
    (void)c; struct frame* f = wl_resource_get_user_data(r);
    if (f->captured) { wl_resource_post_error(r, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_ALREADY_CAPTURED, "capture sent twice"); return; }
    if (!f->buffer) { wl_resource_post_error(r, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_NO_BUFFER, "capture without a buffer"); return; }
    f->captured = true; f->pending = true;
    struct session* s = f->s;
    if (!s || s->stopped) { frame_fail(f, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED); return; }
    if (!aurora_session_client_visible(s->client)) { session_stop(s); return; }
    if (s->kind == SOURCE_TOPLEVEL && aurora_lock_active()) return;   /* waits for the unlock */
    if (s->never || !rects_empty(&s->damage) || (s->kind == SOURCE_TOPLEVEL && s->t && s->t->content)) frame_copy(s, f);   /* something new already: now */
}
static const struct ext_image_copy_capture_frame_v1_interface frame_interface = {
    .destroy = frame_destroy_request, .attach_buffer = frame_attach, .damage_buffer = frame_damage, .capture = frame_capture};
static void frame_gone(struct wl_resource* r) {
    struct frame* f = wl_resource_get_user_data(r);
    if (f->buffer) wl_list_remove(&f->buffer_gone.link);
    if (f->s && f->s->frame == f) f->s->frame = NULL;
    free(f);
}
static void session_create_frame(struct wl_client* c, struct wl_resource* r, uint32_t id) {
    struct session* s = wl_resource_get_user_data(r);
    if (s->frame) { wl_resource_post_error(r, EXT_IMAGE_COPY_CAPTURE_SESSION_V1_ERROR_DUPLICATE_FRAME, "create_frame before the previous frame was destroyed"); return; }
    struct wl_resource* fr = wl_resource_create(c, &ext_image_copy_capture_frame_v1_interface, wl_resource_get_version(r), id);
    struct frame* f = fr ? calloc(1, sizeof(*f)) : NULL;
    if (!f) { if (fr) wl_resource_destroy(fr); wl_client_post_no_memory(c); return; }
    f->resource = fr; f->s = s; s->frame = f; wl_resource_set_implementation(fr, &frame_interface, f, frame_gone);
}
static void session_destroy_request(struct wl_client* c, struct wl_resource* r) { (void)c; wl_resource_destroy(r); }
static const struct ext_image_copy_capture_session_v1_interface session_interface = {.create_frame = session_create_frame, .destroy = session_destroy_request};
static void session_gone(struct wl_resource* r) {
    struct session* s = wl_resource_get_user_data(r);
    if (s->frame) { s->frame->s = NULL; if (s->frame->pending) { s->frame->pending = false; ext_image_copy_capture_frame_v1_send_failed(s->frame->resource, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED); } }
    wl_list_remove(&s->link); free(s->scratch); free(s);
    indicator_check();   /* the indicator may go */
}
static struct session* new_session(struct wl_client* c, int version, uint32_t id, const struct source* src) {
    struct wl_resource* r = wl_resource_create(c, &ext_image_copy_capture_session_v1_interface, version, id);
    struct session* s = r ? calloc(1, sizeof(*s)) : NULL;
    if (!s) { if (r) wl_resource_destroy(r); wl_client_post_no_memory(c); return NULL; }
    s->resource = r; s->client = c; s->never = true; s->created_ms = now_ms();
    s->kind = src ? src->kind : SOURCE_OUTPUT; if (src) { snprintf(s->output, sizeof(s->output), "%s", src->output); s->t = src->t; }
    wl_list_insert(&sessions, &s->link); wl_resource_set_implementation(r, &session_interface, s, session_gone);
    indicator_arm();
    return s;
}
static void copy_create_session(struct wl_client* c, struct wl_resource* r, uint32_t id, struct wl_resource* source, uint32_t options) {
    if (options & ~(uint32_t)EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS) { wl_resource_post_error(r, EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_ERROR_INVALID_OPTION, "unknown option"); return; }
    struct source* src = wl_resource_get_user_data(source);
    struct session* s = new_session(c, wl_resource_get_version(r), id, src); if (!s) return;
    s->cursors = options & EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS;
    printf("[64] AURORA CAPTURE SESSION %s %s cursors=%d\n", s->kind == SOURCE_OUTPUT ? "output" : "window", s->kind == SOURCE_OUTPUT ? s->output : (s->t ? s->t->id : "-"), s->cursors); fflush(stdout);
    if ((s->kind == SOURCE_OUTPUT && !s->output[0]) || (s->kind == SOURCE_TOPLEVEL && !s->t)) { session_stop(s); return; }
    send_constraints(s);
}
/* Pointer cursor sessions: enter/leave/position/hotspot of the pointer over the source; the cursor image itself is
 * painted into output captures on request (paint_cursors) - its own capture session reports stopped. */
static void cursor_destroy_request(struct wl_client* c, struct wl_resource* r) { (void)c; wl_resource_destroy(r); }
static void cursor_get_session(struct wl_client* c, struct wl_resource* r, uint32_t id) {
    struct session* owner = wl_resource_get_user_data(r);
    if (owner->got_session) { wl_resource_post_error(r, EXT_IMAGE_COPY_CAPTURE_CURSOR_SESSION_V1_ERROR_DUPLICATE_SESSION, "get_capture_session sent twice"); return; }
    owner->got_session = true;
    struct wl_resource* sr = wl_resource_create(c, &ext_image_copy_capture_session_v1_interface, wl_resource_get_version(r), id);
    if (!sr) { wl_client_post_no_memory(c); return; }
    struct session* s = calloc(1, sizeof(*s));
    if (!s) { wl_resource_destroy(sr); wl_client_post_no_memory(c); return; }
    s->resource = sr; s->client = c; s->kind = owner->kind; snprintf(s->output, sizeof(s->output), "%s", owner->output); s->t = owner->t; s->created_ms = now_ms();
    wl_list_insert(&sessions, &s->link); wl_resource_set_implementation(sr, &session_interface, s, session_gone);
    session_stop(s);
}
static const struct ext_image_copy_capture_cursor_session_v1_interface cursor_interface = {.destroy = cursor_destroy_request, .get_capture_session = cursor_get_session};
static void cursor_gone(struct wl_resource* r) {
    struct session* s = wl_resource_get_user_data(r); if (!s) return;
    wl_list_remove(&s->link); free(s);
}
static void copy_cursor_session(struct wl_client* c, struct wl_resource* r, uint32_t id, struct wl_resource* source, struct wl_resource* pointer) {
    (void)pointer; struct source* src = wl_resource_get_user_data(source);
    struct wl_resource* cr = wl_resource_create(c, &ext_image_copy_capture_cursor_session_v1_interface, wl_resource_get_version(r), id);
    struct session* s = cr ? calloc(1, sizeof(*s)) : NULL;
    if (!s) { if (cr) wl_resource_destroy(cr); wl_client_post_no_memory(c); return; }
    s->cursor_session = true; s->cursor_resource = cr; s->client = c; s->kind = src ? src->kind : SOURCE_OUTPUT; s->created_ms = now_ms();
    if (src) { snprintf(s->output, sizeof(s->output), "%s", src->output); s->t = src->t; }
    s->stopped = true;   /* never produces frames itself; it is listed for position updates */
    wl_list_insert(&sessions, &s->link); wl_resource_set_implementation(cr, &cursor_interface, s, cursor_gone);
}
static const struct ext_image_copy_capture_manager_v1_interface copy_interface = {
    .create_session = copy_create_session, .create_pointer_cursor_session = copy_cursor_session, .destroy = manager_destroy_request};
static void bind_copy(struct wl_client* c, void* data, uint32_t version, uint32_t id) {
    (void)data; struct wl_resource* r = wl_resource_create(c, &ext_image_copy_capture_manager_v1_interface, (int)version, id);
    if (!r) { wl_client_post_no_memory(c); return; } wl_resource_set_implementation(r, &copy_interface, NULL, NULL);
}

/* ---- desktop.c hooks ---- */
static void cursor_positions(void) {
    int px, py; aurora_host_pointer(&px, &py);
    struct session* s;
    wl_list_for_each(s, &sessions, link) {
        if (!s->cursor_session || !s->cursor_resource) continue;
        int64_t x0, y0; int w, h; bool in = false; int64_t lx = 0, ly = 0;
        if (s->kind == SOURCE_OUTPUT) {
            struct aurora_output* owner; struct aurora_output* o = session_output(s, &owner);
            if (o) { x0 = o->x; y0 = o->y; w = o->w; h = o->h; in = px >= x0 && py >= y0 && px < x0 + w && py < y0 + h;
                lx = (px - x0) * (int64_t)owner->mode_w / (o->w > 0 ? o->w : 1); ly = (py - y0) * (int64_t)owner->mode_h / (o->h > 0 ? o->h : 1); }
        } else if (s->t) {
            struct aurora_window_info info; aurora_host_window_info(s->t->w, &info);
            in = !info.minimized && px >= info.x && py >= info.y && px < info.x + info.w && py < info.y + info.h; lx = px - info.x; ly = py - info.y;
        }
        if (in != s->cursor_in) {
            if (in) { ext_image_copy_capture_cursor_session_v1_send_enter(s->cursor_resource); ext_image_copy_capture_cursor_session_v1_send_hotspot(s->cursor_resource, 0, 0); }
            else ext_image_copy_capture_cursor_session_v1_send_leave(s->cursor_resource);
            s->cursor_in = in;
        }
        if (in && (lx != s->cursor_x || ly != s->cursor_y)) { s->cursor_x = (int)lx; s->cursor_y = (int)ly; ext_image_copy_capture_cursor_session_v1_send_position(s->cursor_resource, s->cursor_x, s->cursor_y); }
    }
}
static void indicator_check(void) {
    bool on = false; uint64_t now = now_ms(); struct session* s;
    wl_list_for_each(s, &sessions, link) if (!s->stopped && !s->cursor_session && now - s->created_ms >= INDICATOR_MS) on = true;
    if (on != indicator_shown) { indicator_shown = on; printf("[64] AURORA SCREEN SHARING %s\n", on ? "on" : "off"); fflush(stdout); aurora_shell_redraw(false); }
}
/* The indicator appears INDICATOR_MS after a session started, even when nothing is painted: one timer per new session
 * (no periodic wake-ups while nothing captures). */
static int indicator_timer(void* data) {
    (void)data; indicator_check(); uint64_t now = now_ms(), wait = 0; struct session* s;
    wl_list_for_each(s, &sessions, link) if (!s->stopped && !s->cursor_session && now - s->created_ms < INDICATOR_MS) {
        uint64_t left = INDICATOR_MS - (now - s->created_ms) + 10; if (!wait || left < wait) wait = left; }
    if (wait && indicator_timer_source) wl_event_source_timer_update(indicator_timer_source, (int)wait);
    return 0;
}
static void indicator_arm(void) { if (indicator_timer_source) wl_event_source_timer_update(indicator_timer_source, INDICATOR_MS + 10); }
/* Windows committed new content: complete their sessions' waiting frames after this dispatch (outside a paint). */
static void content_pass(void* data) {
    (void)data; content_idle = NULL;
    if (aurora_lock_active()) return;   /* windows are not captured while the screen is locked (kept flagged for later) */
    struct session *s, *next;
    wl_list_for_each_safe(s, next, &sessions, link) {
        if (s->stopped || s->cursor_session || s->kind != SOURCE_TOPLEVEL || !s->t || !s->t->content) continue;
        if (!aurora_session_client_visible(s->client)) { session_stop(s); continue; }   /* its user's session is no longer on screen */
        int w, h; if (!session_size(s, &w, &h)) { session_stop(s); continue; }
        if (!s->sent_constraints || w != s->w || h != s->h) { send_constraints(s); continue; }
        s->damage.full = true;
        if (s->frame && s->frame->pending) frame_copy(s, s->frame);
    }
    struct toplevel* t; wl_list_for_each(t, &toplevels, link) t->content = false;
}
void aurora_screencopy_presented(struct aurora_output* o, const int32_t (*rects)[4], int n, bool scene) {
    if (!display) return;
    if (scene) toplevels_sync();
    struct session *s, *next;
    wl_list_for_each_safe(s, next, &sessions, link) {
        if (s->stopped || s->cursor_session || s->kind != SOURCE_OUTPUT) continue;
        if (!aurora_session_client_visible(s->client)) { session_stop(s); continue; }   /* another user's session came on screen */
        struct aurora_output* owner = NULL; struct aurora_output* shown = session_output(s, &owner);
        if (!shown) { session_stop(s); continue; }
        if (owner != o) continue;
        if (s->sent_constraints && (owner->mode_w != s->w || owner->mode_h != s->h)) { send_constraints(s); continue; }
        if (!scene && !s->cursors) continue;   /* only the pointer moved and it is not part of this capture */
        for (int i = 0; i < n; i++) rects_add(&s->damage, rects[i][0], rects[i][1], rects[i][2], rects[i][3], s->w, s->h);
        if (s->frame && s->frame->pending && !rects_empty(&s->damage)) frame_copy(s, s->frame);
    }
    cursor_positions();
}
void aurora_screencopy_content(struct aurora_window* w) {
    struct toplevel* t = display ? toplevel_of(w) : NULL; if (!t) return;
    t->content = true;
    if (!content_idle) content_idle = wl_event_loop_add_idle(wl_display_get_event_loop(display), content_pass, NULL);
}
void aurora_screencopy_window_gone(struct aurora_window* w) { struct toplevel* t = display ? toplevel_of(w) : NULL; if (t) toplevel_remove(t); }
void aurora_screencopy_stop_all(void) {
    struct session* s; int n = 0;
    if (!display) return;
    wl_list_for_each(s, &sessions, link) if (!s->stopped && !s->cursor_session) { session_stop(s); n++; }
    printf("[64] AURORA SCREEN SHARING STOPPED BY USER sessions=%d\n", n); fflush(stdout);
    indicator_check();
}
bool aurora_screencopy_active(void) { return indicator_shown; }

/* The menu-bar indicator: a purple rounded square with a screen symbol while something captures the screen. */
static int indicator_width(void) { return indicator_shown ? 30 : 0; }
static void indicator_draw(int x, int cy) {
    if (!indicator_shown) return;
    ui_rrect(x + 3, cy - 9, 24, 18, 5, 0x8E44EC, 255);
    ui_rrect_stroke(x + 8, cy - 5, 14, 9, 2, 0xFFFFFF, 255);
    ui_blend_rect(x + 13, cy + 5, 4, 2, 0xFFFFFF, 255);
}
/* "capture-windows": the windows with their capture identifiers and desktop rectangles, topmost first (the Screenshot
 * tool's window mode picks the one under a click). Only for the session's user (the control socket's rule). */
static bool control_windows(const char* args, const char* body, struct aurora_control_reply* reply, char* error, size_t size) {
    (void)args; (void)body; (void)error; (void)size; toplevels_sync();
    struct aurora_window* list[MAX_TOPLEVELS]; int n = aurora_host_windows(list, MAX_TOPLEVELS);
    for (int i = 0; i < n; i++) {
        struct toplevel* t = toplevel_of(list[i]); if (!t) continue;
        struct aurora_window_info info; aurora_host_window_info(list[i], &info);
        aurora_control_print(reply, "window id=%s x=%d y=%d w=%d h=%d minimized=%d workspace=%d app=%s\n", t->id, info.x, info.y, info.w, info.h, info.minimized, info.workspace, t->app_id);
    }
    return true;
}
bool aurora_screencopy_init(struct wl_display* d) {
    aurora_control_register("capture-windows", false, control_windows);
    wl_list_init(&toplevels); wl_list_init(&lists); wl_list_init(&sessions); wl_list_init(&sources);
    list_global = wl_global_create(d, &ext_foreign_toplevel_list_v1_interface, 1, NULL, bind_list);
    output_source_global = wl_global_create(d, &ext_output_image_capture_source_manager_v1_interface, 1, NULL, bind_output_sources);
    toplevel_source_global = wl_global_create(d, &ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1, NULL, bind_toplevel_sources);
    copy_global = wl_global_create(d, &ext_image_copy_capture_manager_v1_interface, 1, NULL, bind_copy);
    indicator_timer_source = wl_event_loop_add_timer(wl_display_get_event_loop(d), indicator_timer, NULL);
    if (!list_global || !output_source_global || !toplevel_source_global || !copy_global || !indicator_timer_source) return false;
    static const menubar_status_t indicator = {indicator_width, indicator_draw, UI_ACT_CAPTURE_STOP};
    menubar_status_add(&indicator);
    display = d; return true;
}