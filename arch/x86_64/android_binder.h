/* A binder client of the Android container from the NexusOS side (android_user.c): what Waydroid's host tool does with
 * gbinder. Binder contexts are global per device node (binder.c), so a host process that opens /dev/binder reaches the
 * container's servicemanager (handle 0) and, through it, the services Android publishes there:
 *   servicemanager  "android.os.IServiceManager"   checkService(name) = 2 -> the service's handle
 *   WayDroidService "lineageos.waydroid.IPlatform" (service "waydroidplatform", LineageOS platform in system_server):
 *                   getprop 1, setprop 2, getAppsInfo 3, getAppInfo 4, installApp 5, removeApp 6, launchApp 7,
 *                   getAppName 8, settingsPutString 9, settingsGetString 10, settingsPutInt 11, settingsGetInt 12,
 *                   launchIntent 13
 * Wire format (libbinder/Parcel.java): 4-byte aligned; String = int32 UTF-16 length (-1: null), the UTF-16 units and a
 * NUL; an AIDL call starts with the interface token (int32 strict-mode policy, int32 work source -1, int32 'SYST',
 * String descriptor) and Android 13 services reject trailing data (enforceNoDataAvail); a reply starts with the
 * exception code (0: none). A handle that arrives in a reply is ours only while that buffer lives: BC_INCREFS +
 * BC_ACQUIRE keep it. One thread, client only (no looper: BINDER_SET_MAX_THREADS 0). */
#ifndef ANDROID_BINDER_H
#define ANDROID_BINDER_H
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/android/binder.h>

#define AB_AREA (128 * 1024)
#define AB_FN static __attribute__((unused))   /* a header of helpers: each program uses a part */
#define AB_PLATFORM "lineageos.waydroid.IPlatform"
enum { AB_GETPROP = 1, AB_SETPROP, AB_GET_APPS, AB_GET_APP, AB_INSTALL, AB_REMOVE, AB_LAUNCH, AB_APP_NAME,
       AB_SETTINGS_PUT_STRING, AB_SETTINGS_GET_STRING, AB_SETTINGS_PUT_INT, AB_SETTINGS_GET_INT, AB_LAUNCH_INTENT };

struct ab_parcel { uint8_t d[16384] __attribute__((aligned(8))); size_t n, pos; bool bad; uint32_t handle; };
AB_FN int ab_fd = -1; static void* ab_map;
AB_FN char ab_error[96];   /* the last failure, for diagnostics */

AB_FN void ab_raw(struct ab_parcel* p, const void* data, size_t n) {
    size_t padded = (n + 3) & ~(size_t)3;
    if (p->n + padded > sizeof(p->d)) { p->bad = true; return; }
    memcpy(p->d + p->n, data, n); memset(p->d + p->n + n, 0, padded - n); p->n += padded;
}
AB_FN void ab_i32(struct ab_parcel* p, int32_t v) { ab_raw(p, &v, 4); }
AB_FN void ab_str(struct ab_parcel* p, const char* s) {   /* UTF-8 in, UTF-16 out (BMP and surrogate pairs) */
    if (!s) { ab_i32(p, -1); return; }
    uint16_t units[2048]; int32_t n = 0;
    for (const unsigned char* c = (const unsigned char*)s; *c && n < 2040;) {
        uint32_t cp = *c++;
        if (cp >= 0xF0 && c[0] && c[1] && c[2]) { cp = (cp & 7) << 18 | (c[0] & 63) << 12 | (c[1] & 63) << 6 | (c[2] & 63); c += 3; }
        else if (cp >= 0xE0 && c[0] && c[1]) { cp = (cp & 15) << 12 | (c[0] & 63) << 6 | (c[1] & 63); c += 2; }
        else if (cp >= 0xC0 && c[0]) { cp = (cp & 31) << 6 | (c[0] & 63); c += 1; }
        if (cp >= 0x10000) { cp -= 0x10000; units[n++] = (uint16_t)(0xD800 + (cp >> 10)); units[n++] = (uint16_t)(0xDC00 + (cp & 1023)); }
        else units[n++] = (uint16_t)cp;
    }
    ab_i32(p, n); units[n] = 0; ab_raw(p, units, (size_t)(n + 1) * 2);
}
AB_FN void ab_token(struct ab_parcel* p, const char* descriptor) {
    ab_i32(p, 0); ab_i32(p, -1); ab_i32(p, 0x53595354 /* 'SYST' */); ab_str(p, descriptor);
}
AB_FN int32_t ab_read_i32(struct ab_parcel* p) {
    if (p->pos + 4 > p->n) { p->bad = true; return 0; }
    int32_t v; memcpy(&v, p->d + p->pos, 4); p->pos += 4; return v;
}
/* String16 -> UTF-8 into out (NULL string: returns false, out ""). */
AB_FN bool ab_read_str(struct ab_parcel* p, char* out, size_t size) {
    int32_t n = ab_read_i32(p); if (size) out[0] = 0;
    if (n < 0 || p->bad) return false;
    size_t bytes = ((size_t)(n + 1) * 2 + 3) & ~(size_t)3;
    if (p->pos + bytes > p->n) { p->bad = true; return false; }
    const uint8_t* u = p->d + p->pos; size_t k = 0;
    for (int32_t i = 0; i < n; i++) {
        uint32_t cp = (uint32_t)u[2 * i] | (uint32_t)u[2 * i + 1] << 8;
        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < n) {
            uint32_t lo = (uint32_t)u[2 * i + 2] | (uint32_t)u[2 * i + 3] << 8;
            if (lo >= 0xDC00 && lo < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); i++; }
        }
        char b[4]; int m;
        if (cp < 0x80) { b[0] = (char)cp; m = 1; }
        else if (cp < 0x800) { b[0] = (char)(0xC0 | cp >> 6); b[1] = (char)(0x80 | (cp & 63)); m = 2; }
        else if (cp < 0x10000) { b[0] = (char)(0xE0 | cp >> 12); b[1] = (char)(0x80 | (cp >> 6 & 63)); b[2] = (char)(0x80 | (cp & 63)); m = 3; }
        else { b[0] = (char)(0xF0 | cp >> 18); b[1] = (char)(0x80 | (cp >> 12 & 63)); b[2] = (char)(0x80 | (cp >> 6 & 63)); b[3] = (char)(0x80 | (cp & 63)); m = 4; }
        if (k + (size_t)m + 1 > size) break;
        memcpy(out + k, b, (size_t)m); k += (size_t)m;
    }
    if (size) out[k < size ? k : size - 1] = 0;
    p->pos += bytes; return true;
}

AB_FN bool ab_open(void) {
    if (ab_fd >= 0) return true;
    int fd = open("/dev/binder", O_RDWR | O_CLOEXEC);
    if (fd < 0) { snprintf(ab_error, sizeof(ab_error), "open /dev/binder: %s", strerror(errno)); return false; }
    struct binder_version version = {0}; uint32_t threads = 0;
    if (ioctl(fd, BINDER_VERSION, &version) || version.protocol_version != BINDER_CURRENT_PROTOCOL_VERSION ||
        ioctl(fd, BINDER_SET_MAX_THREADS, &threads)) { snprintf(ab_error, sizeof(ab_error), "binder setup: %s", strerror(errno)); close(fd); return false; }
    void* map = mmap(NULL, AB_AREA, PROT_READ, MAP_PRIVATE | MAP_NORESERVE, fd, 0);
    if (map == MAP_FAILED) { snprintf(ab_error, sizeof(ab_error), "binder mmap: %s", strerror(errno)); close(fd); return false; }
    ab_fd = fd; ab_map = map; return true;
}
AB_FN void ab_close(void) { if (ab_fd >= 0) { munmap(ab_map, AB_AREA); close(ab_fd); ab_fd = -1; } }

/* One synchronous transaction; the reply's data is copied into *reply (and its first object, if a handle, is kept in
 * reply->handle with a strong reference when keep_handle). 0, or -errno / -EPIPE (dead) / -EIO (failed). */
AB_FN int ab_call(uint32_t handle, uint32_t code, const struct ab_parcel* request, struct ab_parcel* reply, bool keep_handle) {
    if (!ab_open()) return -ENODEV;
    struct { uint32_t cmd; struct binder_transaction_data tr; } __attribute__((packed)) out;
    memset(&out, 0, sizeof(out)); out.cmd = BC_TRANSACTION;
    out.tr.target.handle = handle; out.tr.code = code; out.tr.flags = TF_ACCEPT_FDS;
    out.tr.data_size = request->n; out.tr.data.ptr.buffer = (binder_uintptr_t)(uintptr_t)request->d;
    uint8_t in[512] __attribute__((aligned(8)));
    uint8_t cmds[64] __attribute__((aligned(8))); size_t cmd_n = 0;
    struct binder_write_read bwr = {0};
    bwr.write_buffer = (binder_uintptr_t)(uintptr_t)&out; bwr.write_size = sizeof(out);
    reply->n = reply->pos = 0; reply->bad = false; reply->handle = 0;
    for (int rounds = 0; rounds < 10000; rounds++) {
        bwr.read_buffer = (binder_uintptr_t)(uintptr_t)in; bwr.read_size = sizeof(in); bwr.read_consumed = 0;
        if (ioctl(ab_fd, BINDER_WRITE_READ, &bwr) < 0) {
            if (errno == EINTR) continue;
            snprintf(ab_error, sizeof(ab_error), "handle %u code %u: write_read %s", handle, code, strerror(errno)); return -errno;
        }
        bwr.write_buffer += bwr.write_consumed; bwr.write_size -= bwr.write_consumed; bwr.write_consumed = 0;
        for (size_t at = 0; at + 4 <= bwr.read_consumed;) {
            uint32_t cmd; memcpy(&cmd, in + at, 4); at += 4;
            if (cmd == BR_NOOP || cmd == BR_TRANSACTION_COMPLETE || cmd == BR_SPAWN_LOOPER) continue;
            if (cmd == BR_INCREFS || cmd == BR_ACQUIRE || cmd == BR_RELEASE || cmd == BR_DECREFS) { at += sizeof(struct binder_ptr_cookie); continue; }
            if (cmd == BR_DEAD_REPLY) { snprintf(ab_error, sizeof(ab_error), "handle %u code %u: dead", handle, code); return -EPIPE; }
            if (cmd == BR_FAILED_REPLY) { snprintf(ab_error, sizeof(ab_error), "handle %u code %u: failed reply", handle, code); return -EIO; }
            if (cmd == BR_ERROR) { int32_t e; memcpy(&e, in + at, 4); snprintf(ab_error, sizeof(ab_error), "handle %u code %u: BR_ERROR %d", handle, code, e); return -EIO; }
            if (cmd != BR_REPLY) { snprintf(ab_error, sizeof(ab_error), "handle %u code %u: unexpected 0x%x", handle, code, cmd); return -EPROTO; }
            struct binder_transaction_data tr; memcpy(&tr, in + at, sizeof(tr)); at += sizeof(tr);
            size_t n = tr.data_size < sizeof(reply->d) ? tr.data_size : sizeof(reply->d);
            memcpy(reply->d, (const void*)(uintptr_t)tr.data.ptr.buffer, n); reply->n = n;
            if (keep_handle && tr.offsets_size >= sizeof(binder_size_t)) {
                binder_size_t off; memcpy(&off, (const void*)(uintptr_t)tr.data.ptr.offsets, sizeof(off));
                if (off + sizeof(struct flat_binder_object) <= tr.data_size) {
                    struct flat_binder_object fo; memcpy(&fo, (const uint8_t*)(uintptr_t)tr.data.ptr.buffer + off, sizeof(fo));
                    if (fo.hdr.type == BINDER_TYPE_HANDLE) {
                        reply->handle = fo.handle;
                        uint32_t c1 = BC_INCREFS, c2 = BC_ACQUIRE;
                        memcpy(cmds + cmd_n, &c1, 4); memcpy(cmds + cmd_n + 4, &fo.handle, 4);
                        memcpy(cmds + cmd_n + 8, &c2, 4); memcpy(cmds + cmd_n + 12, &fo.handle, 4); cmd_n += 16;
                    }
                }
            }
            uint32_t free_cmd = BC_FREE_BUFFER; binder_uintptr_t buffer = tr.data.ptr.buffer;
            memcpy(cmds + cmd_n, &free_cmd, 4); memcpy(cmds + cmd_n + 4, &buffer, 8); cmd_n += 12;
            struct binder_write_read done = {0};
            done.write_buffer = (binder_uintptr_t)(uintptr_t)cmds; done.write_size = cmd_n;
            while (ioctl(ab_fd, BINDER_WRITE_READ, &done) < 0 && errno == EINTR) {}
            int32_t status = ab_read_i32(reply);
            if (reply->bad) { snprintf(ab_error, sizeof(ab_error), "handle %u code %u: empty reply", handle, code); return -EPROTO; }
            if (status) snprintf(ab_error, sizeof(ab_error), "handle %u code %u: exception %d", handle, code, status);
            return status == 0 ? 0 : -EREMOTEIO;
        }
    }
    return -ETIMEDOUT;
}
/* servicemanager.checkService(name): the service's handle, 0 when it is not registered (yet). */
AB_FN uint32_t ab_service(const char* name) {
    struct ab_parcel q = {0}, r; ab_token(&q, "android.os.IServiceManager"); ab_str(&q, name);
    if (ab_call(0, 2, &q, &r, true)) return 0;
    if (!r.handle) snprintf(ab_error, sizeof(ab_error), "service %s: not registered", name);
    return r.handle;
}
AB_FN uint32_t ab_platform_handle;
AB_FN bool ab_platform(void) {
    if (!ab_platform_handle) ab_platform_handle = ab_service("waydroidplatform");
    return ab_platform_handle != 0;
}
/* IPlatform call with up to three string arguments (NULL ends the list early), integer first when has_int. */
AB_FN int ab_platform_call(uint32_t code, bool has_int, int32_t number, const char* a, const char* b, const char* c,
                            struct ab_parcel* reply) {
    if (!ab_platform()) return -ENOENT;
    struct ab_parcel q = {0}; ab_token(&q, AB_PLATFORM);
    if (has_int) ab_i32(&q, number);
    if (a) ab_str(&q, a);
    if (b) ab_str(&q, b);
    if (c) ab_str(&q, c);
    int status = ab_call(ab_platform_handle, code, &q, reply, false);
    if (status == -EPIPE) ab_platform_handle = 0;   /* system_server restarted: look the service up again */
    return status;
}
AB_FN int ab_setprop(const char* key, const char* value) { struct ab_parcel r; return ab_platform_call(AB_SETPROP, false, 0, key, value, NULL, &r); }
AB_FN int ab_getprop(const char* key, const char* fallback, char* out, size_t size) {
    struct ab_parcel r; int s = ab_platform_call(AB_GETPROP, false, 0, key, fallback, NULL, &r);
    if (!s) ab_read_str(&r, out, size);
    return s;
}
AB_FN int ab_launch(const char* package) { struct ab_parcel r; return ab_platform_call(AB_LAUNCH, false, 0, package, NULL, NULL, &r); }
AB_FN int ab_settings_put_string(int space, const char* key, const char* value) {
    struct ab_parcel r; return ab_platform_call(AB_SETTINGS_PUT_STRING, true, space, key, value, NULL, &r);
}
AB_FN int ab_install(const char* path) {
    struct ab_parcel r; int s = ab_platform_call(AB_INSTALL, false, 0, path, NULL, NULL, &r);
    return s ? s : ab_read_i32(&r);
}
AB_FN int ab_remove(const char* package) {
    struct ab_parcel r; int s = ab_platform_call(AB_REMOVE, false, 0, package, NULL, NULL, &r);
    return s ? s : ab_read_i32(&r);
}
AB_FN int ab_launch_intent(const char* action, const char* uri, char* out, size_t size) {
    struct ab_parcel r; int s = ab_platform_call(AB_LAUNCH_INTENT, false, 0, action, uri, NULL, &r);
    if (!s) ab_read_str(&r, out, size);
    return s;
}
/* IAlarmManager.setTimeZone (transaction 3): Android's time zone, as Settings > Date & time sets it (persist.sys.timezone
 * and the TIMEZONE_CHANGED broadcast); the caller needs SET_TIME_ZONE, which root and system hold. */
AB_FN int ab_set_timezone(const char* zone) {
    uint32_t alarm = ab_service("alarm"); if (!alarm) return -ENOENT;
    struct ab_parcel q = {0}, r; ab_token(&q, "android.app.IAlarmManager"); ab_str(&q, zone);
    return ab_call(alarm, 3, &q, &r, false);
}
/* IAudioService (Android 13: getStreamMaxVolume 22, setStreamVolume 11, as root: package "root"): a stream's volume
 * index at its maximum, so the loudness follows NexusOS's own volume (ChromeOS keeps its Android apps' so). */
AB_FN int ab_stream_volume_max(int32_t stream) {
    uint32_t audio = ab_service("audio"); if (!audio) return -ENOENT;
    struct ab_parcel q = {0}, r; ab_token(&q, "android.media.IAudioService"); ab_i32(&q, stream);
    int s = ab_call(audio, 22, &q, &r, false); if (s) return s;
    int32_t max = ab_read_i32(&r); if (r.bad || max <= 0) return -EPROTO;
    struct ab_parcel v = {0}; ab_token(&v, "android.media.IAudioService");
    ab_i32(&v, stream); ab_i32(&v, max); ab_i32(&v, 0); ab_str(&v, "root");
    return ab_call(audio, 11, &v, &r, false);
}
struct ab_app { char name[128], package[160], component[256]; bool launcher; };
/* getAppsInfo: calls fn for every app; the number of apps or -errno. */
AB_FN int ab_apps(void (*fn)(const struct ab_app* app, void* data), void* data) {
    static struct ab_parcel r; int s = ab_platform_call(AB_GET_APPS, false, 0, NULL, NULL, NULL, &r);
    if (s) return s;
    int32_t count = ab_read_i32(&r); int listed = 0;
    for (int32_t i = 0; i < count && !r.bad; i++) {
        if (ab_read_i32(&r) == 0) continue;   /* a null entry */
        struct ab_app app; memset(&app, 0, sizeof(app)); char action[128], intent[512], cpkg[160], cls[256];
        ab_read_str(&r, app.name, sizeof(app.name)); ab_read_str(&r, app.package, sizeof(app.package));
        ab_read_str(&r, action, sizeof(action)); ab_read_str(&r, intent, sizeof(intent));
        ab_read_str(&r, cpkg, sizeof(cpkg)); ab_read_str(&r, cls, sizeof(cls));
        snprintf(app.component, sizeof(app.component), "%s/%s", cpkg, cls);
        int32_t categories = ab_read_i32(&r);
        for (int32_t k = 0; k < categories && !r.bad; k++) {
            char category[128]; ab_read_str(&r, category, sizeof(category));
            if (!strcmp(category, "android.intent.category.LAUNCHER")) app.launcher = true;
        }
        if (r.bad) break;
        fn(&app, data); listed++;
    }
    return r.bad ? -EPROTO : listed;
}
#endif
