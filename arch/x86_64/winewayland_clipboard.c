/*
 * NexusOS: the clipboard and file drag and drop for Wine 10.0's Wayland driver (winewayland.so, built by
 * arch/x86_64/winewayland_build.py; LGPL-2.1-or-later like Wine).
 *
 * Wine 10.0's win32u already gives drivers the Win32 clipboard (NtUserOpenClipboard/SetClipboardData/...) and file drops
 * on a window (NtUserDragDropCall WINE_DRAG_DROP_POST -> WM_DROPFILES), so everything here is unix-side code in each
 * Wine process; the PE side (winewayland.drv) stays Wine 10.0's.
 *   Wayland -> Win32: the process whose window has the keyboard focus receives wl_data_device.selection; a text offer
 *     (text/plain;charset=utf-8, UTF8_STRING, text/plain, STRING, TEXT) becomes CF_UNICODETEXT (LF -> CRLF), a
 *     text/uri-list becomes CF_HDROP (DOS paths). Offers of this Wine prefix's own sources are skipped.
 *   Win32 -> Wayland: while one of its windows has the keyboard focus, the event thread (which now polls with a 250 ms
 *     timeout, waylanddrv_main.c) watches the Win32 clipboard sequence; a change offers CF_UNICODETEXT / CF_HDROP as a
 *     wl_data_source set with the last input serial; requests are served from the Win32 clipboard of the moment.
 *   Drops: a text/uri-list dragged onto a Wine window is accepted (copy) and posted as WM_DROPFILES at the drop point.
 */
#if 0
#pragma makedep unix
#endif

#define _GNU_SOURCE   /* pipe2 */
#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "waylanddrv.h"
#include "ntuser.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(clipboard);

#define MAX_TYPES 24
#define MAX_DATA (16u << 20)
struct offer { struct wl_data_offer *wl; char types[MAX_TYPES][80]; int count; };
static struct wl_data_device_manager *manager; static uint32_t manager_version;
static struct wl_data_device *device; static struct wl_seat *seat;
static struct offer *selection_offer, *pending_offer, *drag_offer;
static HWND drag_hwnd; static POINT drag_point; static uint32_t drag_serial;
static struct wl_data_source *source;
static DWORD exported_seq = ~0u, imported_seq = ~0u; static uint32_t input_serial;
static char marker[96];
static const char *const TEXT_TYPES[] = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "STRING", "TEXT"};

static void nexus_log(const char *what, const char *detail)   /* one line on the process' stderr, for NexusOS tests */
{
    char line[256]; int n = snprintf(line, sizeof(line), "[64] WINE CLIPBOARD %s %s\n", what, detail ? detail : "");
    if (n > 0) write(2, line, n < (int)sizeof(line) ? n : (int)sizeof(line) - 1);
}
static const char *prefix_marker(void)
{
    if (!marker[0])
    {
        const char *p = getenv("WINEPREFIX"), *home = getenv("HOME"); char path[512]; unsigned int h = 2166136261u;
        snprintf(path, sizeof(path), "%s", p && *p ? p : home ? home : "/"); if (!(p && *p)) strncat(path, "/.wine", sizeof(path) - strlen(path) - 1);
        for (const char *c = path; *c; c++) h = (h ^ (unsigned char)*c) * 16777619u;
        snprintf(marker, sizeof(marker), "application/x-nexus-wine-clipboard-%08x", h);
    }
    return marker;
}
static BOOL offer_has(const struct offer *o, const char *type) { for (int i = 0; i < o->count; i++) if (!strcmp(o->types[i], type)) return TRUE; return FALSE; }
static void offer_free(struct offer *o) { if (!o) return; if (o->wl) wl_data_offer_destroy(o->wl); free(o); }
static HWND focused_hwnd(void)
{
    HWND hwnd; pthread_mutex_lock(&process_wayland.keyboard.mutex); hwnd = process_wayland.keyboard.focused_hwnd; pthread_mutex_unlock(&process_wayland.keyboard.mutex);
    return hwnd;
}

/* ---------------------------------------------------------------- data transfer */
static char *receive(struct wl_data_offer *wl, const char *type, size_t *size)
{
    int fds[2]; char *data = NULL; size_t used = 0, cap = 0;
    if (pipe2(fds, O_CLOEXEC)) return NULL;
    wl_data_offer_receive(wl, type, fds[1]); close(fds[1]);
    wl_display_flush(process_wayland.wl_display);
    for (;;)
    {
        struct pollfd p = {fds[0], POLLIN, 0}; ssize_t n;
        if (poll(&p, 1, 3000) <= 0) break;
        if (used + 65536 + 1 > cap) { char *m; if (cap >= MAX_DATA) break; cap = cap ? cap * 2 : 65536 * 2; if (!(m = realloc(data, cap))) break; data = m; }
        n = read(fds[0], data + used, cap - used - 1);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        used += n;
    }
    close(fds[0]);
    if (data) data[used] = 0;
    *size = used;
    return data;
}
static BOOL write_all(int fd, const char *data, size_t size)
{
    int flags = fcntl(fd, F_GETFL); if (flags >= 0) fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    while (size)
    {
        ssize_t n = write(fd, data, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return FALSE;
        data += n; size -= n;
    }
    return TRUE;
}
static WCHAR *dos_name(const char *path)   /* a unix path as a DOS path (winex11's get_dos_file_name) */
{
    ULONG len = strlen(path) + 9; WCHAR *ret = malloc(len * sizeof(WCHAR));
    if (!ret) return NULL;
    if (wine_unix_to_nt_file_name(path, ret, &len)) { free(ret); return NULL; }
    if (ret[5] == ':') memmove(ret, ret + 4, (len - 4) * sizeof(WCHAR)); else ret[1] = '\\';
    return ret;
}
static char *unix_name(const WCHAR *dos)   /* a DOS path as a unix path (winex11's get_unix_file_name) */
{
    UNICODE_STRING nt; OBJECT_ATTRIBUTES attr; ULONG size = 256; NTSTATUS status; char *buffer = NULL; size_t len = wcslen(dos); WCHAR *p;
    if (!(nt.Buffer = p = malloc((len + 8) * sizeof(WCHAR)))) return NULL;
    static const WCHAR nt_prefix[] = {'\\', '?', '?', '\\'};   /* (no L"" in unix code: wchar_t is not WCHAR) */
    memcpy(p, nt_prefix, sizeof(nt_prefix)); memcpy(p + 4, dos, (len + 1) * sizeof(WCHAR));
    nt.Length = (len + 4) * sizeof(WCHAR); nt.MaximumLength = (len + 8) * sizeof(WCHAR);
    InitializeObjectAttributes(&attr, &nt, 0, 0, NULL);
    for (;;)
    {
        if (!(buffer = malloc(size))) break;
        status = wine_nt_to_unix_file_name(&attr, buffer, &size, FILE_OPEN_IF);
        if (status != STATUS_BUFFER_TOO_SMALL) { if (status) { free(buffer); buffer = NULL; } break; }
        free(buffer); buffer = NULL;
    }
    free(nt.Buffer); return buffer;
}
static int hexval(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
/* text/uri-list -> struct drop_files + double-NUL-terminated WCHAR paths (file: URIs only) */
static struct drop_files *uri_list_to_drop(const char *list, size_t size, size_t *ret_size)
{
    size_t cap = 4096, used = sizeof(struct drop_files); struct drop_files *drop = malloc(cap); const char *p = list, *end = list + size; BOOL any = FALSE;
    if (!drop) return NULL;
    memset(drop, 0, sizeof(*drop)); drop->pFiles = sizeof(*drop); drop->fWide = TRUE;
    while (p < end)
    {
        const char *e = memchr(p, '\n', end - p); size_t n = e ? (size_t)(e - p) : (size_t)(end - p); char path[4096]; size_t k = 0; WCHAR *dos;
        if (n && p[n - 1] == '\r') n--;
        if (n > 7 && !strncmp(p, "file://", 7) && p[0] != '#')
        {
            const char *u = p + 7; if (*u != '/') { u = memchr(u, '/', n - 7); }   /* file://host/path */
            for (; u && u < p + n && k + 1 < sizeof(path); u++)
            {
                if (*u == '%' && u + 2 < p + n && hexval(u[1]) >= 0 && hexval(u[2]) >= 0) { path[k++] = (char)(hexval(u[1]) * 16 + hexval(u[2])); u += 2; }
                else path[k++] = *u;
            }
            path[k] = 0;
            if (k && (dos = dos_name(path)))
            {
                size_t bytes = (wcslen(dos) + 1) * sizeof(WCHAR);
                if (used + bytes + sizeof(WCHAR) > cap) { void *m = realloc(drop, cap * 2 + bytes); if (!m) { free(dos); break; } drop = m; cap = cap * 2 + bytes; }
                memcpy((char *)drop + used, dos, bytes); used += bytes; any = TRUE; free(dos);
            }
        }
        p += n; while (p < end && (*p == '\r' || *p == '\n')) p++;
    }
    if (!any) { free(drop); return NULL; }
    *(WCHAR *)((char *)drop + used) = 0; used += sizeof(WCHAR);
    *ret_size = used; return drop;
}

/* ---------------------------------------------------------------- Wayland -> Win32 */
static BOOL open_clipboard(void)
{
    for (int i = 0; i < 20; i++) { if (NtUserOpenClipboard(0, 0)) return TRUE; usleep(10000); }
    return FALSE;
}
static void import_offer(struct offer *o)
{
    const char *type = NULL; size_t size = 0; char *data; BOOL files = offer_has(o, "text/uri-list");
    char detail[160];
    if (offer_has(o, prefix_marker())) return;   /* this prefix's own clipboard */
    for (unsigned i = 0; i < ARRAY_SIZE(TEXT_TYPES) && !type; i++) if (offer_has(o, TEXT_TYPES[i])) type = TEXT_TYPES[i];
    if (!type && !files) return;
    if (!(data = receive(o->wl, files && !type ? "text/uri-list" : type, &size))) return;
    if (!open_clipboard()) { free(data); return; }
    NtUserEmptyClipboard();
    if (type)
    {
        DWORD wlen = 0; WCHAR *w; size_t lines = 0, k = 0;
        for (size_t i = 0; i < size; i++) if (data[i] == '\n') lines++;
        RtlUTF8ToUnicodeN(NULL, 0, &wlen, data, size);
        if ((w = malloc(wlen + (lines + 1) * sizeof(WCHAR) * 2 + sizeof(WCHAR))))
        {
            WCHAR *u = malloc(wlen + sizeof(WCHAR)); DWORD got = 0;
            if (u && !RtlUTF8ToUnicodeN(u, wlen, &got, data, size))
            {
                for (DWORD i = 0; i < got / sizeof(WCHAR); i++) { if (u[i] == '\n' && (!i || u[i - 1] != '\r')) w[k++] = '\r'; w[k++] = u[i]; }
                w[k++] = 0;
                struct set_clipboard_params params = {.data = w, .size = k * sizeof(WCHAR)};
                NtUserSetClipboardData(CF_UNICODETEXT, 0, &params);
            }
            free(u); free(w);
        }
    }
    if (files)
    {
        size_t usize = size; char *uris = type ? receive(o->wl, "text/uri-list", &usize) : data; size_t drop_size;
        struct drop_files *drop = uris ? uri_list_to_drop(uris, usize, &drop_size) : NULL;
        if (drop) { struct set_clipboard_params params = {.data = drop, .size = drop_size}; NtUserSetClipboardData(CF_HDROP, 0, &params); free(drop); }
        if (uris != data) free(uris);
    }
    NtUserCloseClipboard();
    imported_seq = exported_seq = NtUserGetClipboardSequenceNumber();
    snprintf(detail, sizeof(detail), "type=%s bytes=%zu files=%d", type ? type : "text/uri-list", size, files);
    nexus_log("IMPORTED", detail);
    free(data);
}

/* ---------------------------------------------------------------- Win32 -> Wayland */
static void source_send(void *data, struct wl_data_source *wl, const char *type, int fd)
{
    BOOL files = !strcmp(type, "text/uri-list"); struct get_clipboard_params params = {.data_only = TRUE}; size_t cap = 4096; HANDLE got = 0;   /* data_only: the bytes, not a cached handle */
    if (!open_clipboard()) { close(fd); return; }
    params.data = malloc(cap);
    for (; params.data;)
    {
        params.size = cap;
        if ((got = NtUserGetClipboardData(files ? CF_HDROP : CF_UNICODETEXT, &params))) break;
        if (!params.data_size || params.data_size > MAX_DATA) break;
        free(params.data); cap = params.data_size; params.data_size = 0; params.data = malloc(cap);
    }
    NtUserCloseClipboard();
    if (got && params.data && !files)
    {
        const WCHAR *w = params.data; size_t n = params.size / sizeof(WCHAR), k = 0; DWORD len = 0;
        while (k < n && w[k]) k++;
        WCHAR *plain = malloc((k + 1) * sizeof(WCHAR)); size_t m = 0;
        if (plain)
        {
            for (size_t i = 0; i < k; i++) if (!(w[i] == '\r' && i + 1 < k && w[i + 1] == '\n')) plain[m++] = w[i];
            RtlUnicodeToUTF8N(NULL, 0, &len, plain, m * sizeof(WCHAR));
            char *utf8 = malloc(len + 1); DWORD out = 0;
            if (utf8 && !RtlUnicodeToUTF8N(utf8, len, &out, plain, m * sizeof(WCHAR))) write_all(fd, utf8, out);
            free(utf8); free(plain);
        }
    }
    else if (got && params.data && params.size >= sizeof(struct drop_files))
    {
        const struct drop_files *drop = params.data; char *list = NULL; size_t used = 0;
        if (drop->fWide && drop->pFiles < params.size)
        {
            for (const WCHAR *p = (const WCHAR *)((const char *)drop + drop->pFiles); (const char *)p < (const char *)params.data + params.size && *p; p += wcslen(p) + 1)
            {
                char *path = unix_name(p); size_t need; char *m;
                if (!path) continue;
                need = used + strlen(path) * 3 + 16;
                if ((m = realloc(list, need))) { list = m; used += sprintf(list + used, "file://");
                    for (const unsigned char *c = (const unsigned char *)path; *c; c++)
                        used += (*c > 32 && *c < 127 && *c != '%' && *c != '#' && *c != '?') ? sprintf(list + used, "%c", *c) : sprintf(list + used, "%%%02X", *c);
                    used += sprintf(list + used, "\r\n"); }
                free(path);
            }
        }
        if (list) write_all(fd, list, used);
        free(list);
    }
    free(params.data); close(fd);
}
static void source_target(void *data, struct wl_data_source *wl, const char *type) {}
static void source_cancelled(void *data, struct wl_data_source *wl) { if (wl == source) source = NULL; wl_data_source_destroy(wl); }
static void source_drop_performed(void *data, struct wl_data_source *wl) {}
static void source_finished(void *data, struct wl_data_source *wl) {}
static void source_action(void *data, struct wl_data_source *wl, uint32_t action) {}
static const struct wl_data_source_listener source_listener = {source_target, source_send, source_cancelled, source_drop_performed, source_finished, source_action};

void nexus_clipboard_tick(void)
{
    DWORD seq; BOOL text, files; char detail[64];
    if (!device || !focused_hwnd() || !input_serial) return;
    if (pending_offer) { struct offer *o = pending_offer; pending_offer = NULL; import_offer(o); }   /* offered before the focus came */
    seq = NtUserGetClipboardSequenceNumber();
    if (seq == exported_seq || seq == imported_seq) return;
    exported_seq = seq;
    text = NtUserIsClipboardFormatAvailable(CF_UNICODETEXT); files = NtUserIsClipboardFormatAvailable(CF_HDROP);
    if (!text && !files) return;
    if (source) { wl_data_source_destroy(source); source = NULL; }
    if (!(source = wl_data_device_manager_create_data_source(manager))) return;
    wl_data_source_add_listener(source, &source_listener, NULL);
    if (text) for (unsigned i = 0; i < ARRAY_SIZE(TEXT_TYPES); i++) wl_data_source_offer(source, TEXT_TYPES[i]);
    if (files) wl_data_source_offer(source, "text/uri-list");
    wl_data_source_offer(source, prefix_marker());
    wl_data_device_set_selection(device, source, input_serial);
    wl_display_flush(process_wayland.wl_display);
    snprintf(detail, sizeof(detail), "seq=%u text=%d files=%d", (unsigned)seq, text, files);
    nexus_log("EXPORTED", detail);
}

/* ---------------------------------------------------------------- the data device */
static void offer_offer(void *data, struct wl_data_offer *wl, const char *type)
{
    struct offer *o = data; if (o->count < MAX_TYPES && strlen(type) < sizeof(o->types[0])) strcpy(o->types[o->count++], type);
}
static void offer_source_actions(void *data, struct wl_data_offer *wl, uint32_t actions) {}
static void offer_action(void *data, struct wl_data_offer *wl, uint32_t action) {}
static const struct wl_data_offer_listener offer_listener = {offer_offer, offer_source_actions, offer_action};

static void device_data_offer(void *data, struct wl_data_device *d, struct wl_data_offer *wl)
{
    struct offer *o = calloc(1, sizeof(*o));
    if (!o) { wl_data_offer_destroy(wl); return; }
    o->wl = wl; wl_data_offer_add_listener(wl, &offer_listener, o);
}
static void device_enter(void *data, struct wl_data_device *d, uint32_t serial, struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y, struct wl_data_offer *wl)
{
    struct offer *o = wl ? wl_data_offer_get_user_data(wl) : NULL;
    if (drag_offer && drag_offer != o) offer_free(drag_offer);
    drag_offer = o; drag_hwnd = surface ? wl_surface_get_user_data(surface) : 0; drag_serial = serial;
    drag_point.x = wl_fixed_to_int(x); drag_point.y = wl_fixed_to_int(y);
    if (!o) return;
    if (offer_has(o, "text/uri-list") && drag_hwnd)
    {
        wl_data_offer_accept(o->wl, serial, "text/uri-list");
        if (manager_version >= 3) wl_data_offer_set_actions(o->wl, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    }
    else wl_data_offer_accept(o->wl, serial, NULL);
}
static void device_leave(void *data, struct wl_data_device *d) { if (drag_offer) { offer_free(drag_offer); drag_offer = NULL; } }
static void device_motion(void *data, struct wl_data_device *d, uint32_t time, wl_fixed_t x, wl_fixed_t y) { drag_point.x = wl_fixed_to_int(x); drag_point.y = wl_fixed_to_int(y); }
static void device_drop(void *data, struct wl_data_device *d)
{
    struct offer *o = drag_offer; size_t size = 0, drop_size = 0; char *list; struct drop_files *drop; char detail[160];
    drag_offer = NULL;
    if (!o) return;
    if (offer_has(o, "text/uri-list") && drag_hwnd && (list = receive(o->wl, "text/uri-list", &size)))
    {
        if ((drop = uri_list_to_drop(list, size, &drop_size)))
        {
            drop->pt = drag_point; drop->fNC = FALSE;
            NtUserMessageCall(drag_hwnd, WINE_DRAG_DROP_POST, drop_size, (LPARAM)drop, NULL, NtUserDragDropCall, FALSE);
            snprintf(detail, sizeof(detail), "hwnd=%p bytes=%zu at=%d,%d", drag_hwnd, drop_size, (int)drag_point.x, (int)drag_point.y);
            nexus_log("DROPPED", detail);
            free(drop);
        }
        free(list);
        if (manager_version >= 3) wl_data_offer_finish(o->wl);
    }
    offer_free(o);
}
static void device_selection(void *data, struct wl_data_device *d, struct wl_data_offer *wl)
{
    struct offer *o = wl ? wl_data_offer_get_user_data(wl) : NULL;
    if (selection_offer && selection_offer != o) { if (pending_offer == selection_offer) pending_offer = NULL; offer_free(selection_offer); }
    selection_offer = o;
    if (!o) return;
    { char detail[96]; snprintf(detail, sizeof(detail), "types=%d focused=%d", o->count, focused_hwnd() != 0); nexus_log("OFFERED", detail); }
    if (focused_hwnd()) import_offer(o); else pending_offer = o;
}
static const struct wl_data_device_listener device_listener = {device_data_offer, device_enter, device_leave, device_motion, device_drop, device_selection};

static void create_device(void)
{
    if (device || !manager || !seat) return;
    if ((device = wl_data_device_manager_get_data_device(manager, seat))) wl_data_device_add_listener(device, &device_listener, NULL);
}
void nexus_clipboard_global(struct wl_registry *registry, uint32_t id, uint32_t version)
{
    manager_version = version < 3 ? version : 3;
    manager = wl_registry_bind(registry, id, &wl_data_device_manager_interface, manager_version);
    create_device();
}
void nexus_clipboard_seat(struct wl_seat *wl_seat) { seat = wl_seat; create_device(); }
void nexus_clipboard_serial(uint32_t serial) { if (serial) input_serial = serial; }
