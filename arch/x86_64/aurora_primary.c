/* The primary selection: see aurora_primary.h. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server.h>
#include "primary-selection-unstable-v1-server-protocol.h"
#include "aurora_primary.h"
#include "aurora_protocols.h"

#define MAX_TYPES 64
struct psource {
    struct wl_resource* resource;          /* NULL: X11's (static) or the client destroyed it */
    char* types[MAX_TYPES]; int ntypes;
    unsigned refs;                          /* offers made of it + 1 while its resource lives */
    bool x11;
};
struct pdevice { struct wl_list link; struct wl_resource* resource; };
static struct wl_list devices;
static struct psource* current;             /* the selection */
static struct psource x11_owner = {.x11 = true, .refs = 1};
static bool ready;

static void source_unref(struct psource* s) {
    if (!s || s->x11 || --s->refs) return;
    for (int i = 0; i < s->ntypes; i++) free(s->types[i]);
    free(s);
}
static bool has_type(const struct psource* s, const char* mime) { for (int i = 0; i < s->ntypes; i++) if (!strcmp(s->types[i], mime)) return true; return false; }

/* ---- offers ---- */
static void offer_receive(struct wl_client* c, struct wl_resource* r, const char* mime, int32_t fd) {
    struct psource* s = wl_resource_get_user_data(r);
    if (s && s == current && aurora_host_client_focused(c) && has_type(s, mime)) {   /* only the focused program reads it */
        if (s->x11) { aurora_xwm_primary_send(mime, fd); return; }
        if (s->resource) zwp_primary_selection_source_v1_send_send(s->resource, mime, fd);
    }
    close(fd);
}
static void offer_destroy_request(struct wl_client* c, struct wl_resource* r) { (void)c; wl_resource_destroy(r); }
static const struct zwp_primary_selection_offer_v1_interface offer_interface = {.receive = offer_receive, .destroy = offer_destroy_request};
static void offer_gone(struct wl_resource* r) { source_unref(wl_resource_get_user_data(r)); }
static void offer_to(struct pdevice* d) {
    struct wl_client* c = wl_resource_get_client(d->resource);
    if (!aurora_host_client_focused(c)) return;
    if (!current) { zwp_primary_selection_device_v1_send_selection(d->resource, NULL); return; }
    struct wl_resource* o = wl_resource_create(c, &zwp_primary_selection_offer_v1_interface, wl_resource_get_version(d->resource), 0);
    if (!o) { wl_client_post_no_memory(c); return; }
    current->refs++; wl_resource_set_implementation(o, &offer_interface, current, offer_gone);
    zwp_primary_selection_device_v1_send_data_offer(d->resource, o);
    for (int i = 0; i < current->ntypes; i++) zwp_primary_selection_offer_v1_send_offer(o, current->types[i]);
    zwp_primary_selection_device_v1_send_selection(d->resource, o);
}
static void offer_all(void) { struct pdevice* d; wl_list_for_each(d, &devices, link) offer_to(d); }
static void set_current(struct psource* s) {
    if (s == current) return;
    struct psource* old = current; current = s;
    if (old && !old->x11 && old->resource) zwp_primary_selection_source_v1_send_cancelled(old->resource);
    offer_all();
    aurora_xwm_primary_changed(current, current && current->x11);   /* X11 PRIMARY follows */
}

/* ---- sources ---- */
static void source_offer(struct wl_client* c, struct wl_resource* r, const char* mime) {
    struct psource* s = wl_resource_get_user_data(r);
    if (!s || s->ntypes >= MAX_TYPES || has_type(s, mime) || strlen(mime) > 255) return;
    char* copy = strdup(mime); if (!copy) { wl_client_post_no_memory(c); return; }
    s->types[s->ntypes++] = copy;
}
static void source_destroy_request(struct wl_client* c, struct wl_resource* r) { (void)c; wl_resource_destroy(r); }
static const struct zwp_primary_selection_source_v1_interface source_interface = {.offer = source_offer, .destroy = source_destroy_request};
static void source_gone(struct wl_resource* r) {
    struct psource* s = wl_resource_get_user_data(r); if (!s) return;
    s->resource = NULL;
    if (current == s) { current = NULL; offer_all(); aurora_xwm_primary_changed(NULL, false); }
    source_unref(s);
}
static void create_source(struct wl_client* c, struct wl_resource* manager, uint32_t id) {
    struct wl_resource* r = wl_resource_create(c, &zwp_primary_selection_source_v1_interface, wl_resource_get_version(manager), id);
    struct psource* s = r ? calloc(1, sizeof(*s)) : NULL;
    if (!s) { if (r) wl_resource_destroy(r); wl_client_post_no_memory(c); return; }
    s->resource = r; s->refs = 1; wl_resource_set_implementation(r, &source_interface, s, source_gone);
}

/* ---- devices ---- */
static void device_set_selection(struct wl_client* c, struct wl_resource* r, struct wl_resource* source, uint32_t serial) {
    (void)r; (void)serial;
    if (!aurora_host_client_focused(c)) return;   /* a background program cannot replace what the user selected */
    struct psource* s = source ? wl_resource_get_user_data(source) : NULL;
    set_current(s);
}
static void device_destroy_request(struct wl_client* c, struct wl_resource* r) { (void)c; wl_resource_destroy(r); }
static const struct zwp_primary_selection_device_v1_interface device_interface = {.set_selection = device_set_selection, .destroy = device_destroy_request};
static void device_gone(struct wl_resource* r) { struct pdevice* d = wl_resource_get_user_data(r); wl_list_remove(&d->link); free(d); }
static void get_device(struct wl_client* c, struct wl_resource* manager, uint32_t id, struct wl_resource* seat) {
    (void)seat; struct wl_resource* r = wl_resource_create(c, &zwp_primary_selection_device_v1_interface, wl_resource_get_version(manager), id);
    struct pdevice* d = r ? calloc(1, sizeof(*d)) : NULL;
    if (!d) { if (r) wl_resource_destroy(r); wl_client_post_no_memory(c); return; }
    d->resource = r; wl_list_insert(&devices, &d->link); wl_resource_set_implementation(r, &device_interface, d, device_gone);
    offer_to(d);
}
static void manager_destroy_request(struct wl_client* c, struct wl_resource* r) { (void)c; wl_resource_destroy(r); }
static const struct zwp_primary_selection_device_manager_v1_interface manager_interface = {.create_source = create_source, .get_device = get_device, .destroy = manager_destroy_request};
static void bind_manager(struct wl_client* c, void* data, uint32_t version, uint32_t id) {
    (void)data; struct wl_resource* r = wl_resource_create(c, &zwp_primary_selection_device_manager_v1_interface, (int)version, id);
    if (!r) { wl_client_post_no_memory(c); return; } wl_resource_set_implementation(r, &manager_interface, NULL, NULL);
}

/* ---- desktop.c and aurora_xwm.c ---- */
bool aurora_primary_init(struct wl_display* display) {
    wl_list_init(&devices); ready = true;
    return wl_global_create(display, &zwp_primary_selection_device_manager_v1_interface, 1, NULL, bind_manager) != NULL;
}
void aurora_primary_focus(void) { if (ready) offer_all(); }
void aurora_primary_clear(void) { if (ready) set_current(NULL); }
void aurora_primary_from_x11(const char* const* mimes, int count) {
    if (!ready) return;
    if (count <= 0) { if (current == &x11_owner) set_current(NULL); return; }
    for (int i = 0; i < x11_owner.ntypes; i++) free(x11_owner.types[i]);
    x11_owner.ntypes = 0;
    for (int i = 0; i < count && x11_owner.ntypes < MAX_TYPES; i++) { char* copy = strdup(mimes[i]); if (copy) x11_owner.types[x11_owner.ntypes++] = copy; }
    if (current == &x11_owner) offer_all();   /* new types of the same owner */
    else set_current(&x11_owner);
}
int aurora_primary_types(const char** types, int capacity) {
    int n = 0; if (!current || current->x11) return 0;
    for (int i = 0; i < current->ntypes && n < capacity; i++) types[n++] = current->types[i];
    return n;
}
bool aurora_primary_send(const char* mime, int fd) {
    if (!current || current->x11 || !current->resource || !mime || !has_type(current, mime)) { close(fd); return false; }
    zwp_primary_selection_source_v1_send_send(current->resource, mime, fd); close(fd); return true;
}
