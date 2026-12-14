/* winegfx: which renderer Direct3D 8, 9, 10 and 11 use for Windows programs (Wine) on NexusOS.
 *
 *   winegfx [status]                             the prefix's renderer, what is installed, per-program choices
 *   winegfx wined3d | dxvk                       for every program of the prefix
 *   winegfx app NAME.exe wined3d|dxvk|default    for one program (by its file name), kept in the prefix
 *   winegfx run wined3d|dxvk PROGRAM [ARGS...]   one run of a program with that renderer; nothing is kept
 *
 *   wined3d  Wine's own Direct3D on OpenGL: Mesa llvmpipe on the CPU, or the host GPU through virgl with the launcher's
 *            --gpu. The default, and the faster one here.
 *   dxvk     DXVK (/usr/lib/dxvk, arch/x86_64/gamegfx_install.py) on Vulkan, which NexusOS renders on the CPU (Mesa
 *            lavapipe). For programs that do not work with wined3d.
 * DirectDraw and Direct3D 1-7 always run on wined3d. Direct3D 12 runs on Wine's vkd3d (Vulkan) and needs Wine's own
 * dxgi.dll: a Direct3D 12 program in a prefix switched to dxvk needs "winegfx app NAME.exe wined3d".
 *
 * The prefix is $WINEPREFIX, else ~/.wine. "dxvk" links DXVK's d3d8/d3d9/d3d10core/d3d11/dxgi into the prefix
 * (system32: 64-bit, syswow64: 32-bit; Wine's files are kept as NAME.dll.wined3d) and sets their load order to native
 * first (HKCU\Software\Wine\DllOverrides); "wined3d" removes both. DXVK's Direct3D 10/11 only work with DXVK's dxgi.dll
 * (Wine's refuses their device; measured with DXVK 2.7.1 and 3.1.1), so dxgi belongs to the set. "app" writes
 * HKCU\Software\Wine\AppDefaults\NAME.exe\DllOverrides. "run" only sets WINEDLLOVERRIDES for that process. The choice
 * is recorded in PREFIX/nexus-gfx.conf for "status". */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define DXVK_DEFAULT "/usr/lib/dxvk"
#define WINE "/usr/bin/wine"
static const char* const DLLS[] = {"d3d8", "d3d9", "d3d10core", "d3d11", "dxgi"};
#define DLL_COUNT (sizeof(DLLS) / sizeof(DLLS[0]))
static const struct { const char *windows, *dxvk; } ARCHES[] = {{"system32", "x64"}, {"syswow64", "x32"}};
static char prefix[PATH_MAX];
static const char* dxvk_dir = DXVK_DEFAULT;   /* WINEGFX_DXVK: another DXVK folder (tests compare releases) */

static bool exists(const char* path) { struct stat st; return !lstat(path, &st); }
static void dxvk_version(char* text, size_t size) {
    char path[PATH_MAX]; snprintf(path, sizeof(path), "%s/version", dxvk_dir); snprintf(text, size, "?"); FILE* f = fopen(path, "re"); if (!f) return;
    if (fgets(text, (int)size, f)) text[strcspn(text, "\r\n")] = 0;
    fclose(f);
}
static bool dxvk_installed(void) {
    char path[PATH_MAX];
    for (unsigned a = 0; a < 2; a++) for (unsigned i = 0; i < DLL_COUNT; i++) {
        snprintf(path, sizeof(path), "%s/%s/%s.dll", dxvk_dir, ARCHES[a].dxvk, DLLS[i]); if (access(path, R_OK)) return false;
    }
    return true;
}
/* Run a program and wait; its output goes to /dev/null unless show. Returns the exit status (-1: could not run). */
static int run(bool show, char* const argv[]) {
    pid_t pid = fork(); if (pid < 0) return -1;
    if (!pid) {
        if (!show) { int null = open("/dev/null", O_RDWR); if (null >= 0) { dup2(null, 1); dup2(null, 2); } }
        execv(argv[0], argv); _exit(127);
    }
    int status; while (waitpid(pid, &status, 0) < 0) if (errno != EINTR) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
static bool prefix_ready(void) {
    char path[PATH_MAX]; snprintf(path, sizeof(path), "%s/drive_c/windows/system32", prefix);
    if (exists(path)) return true;
    fprintf(stderr, "winegfx: creating the Wine prefix %s (this takes a while)...\n", prefix);
    char* argv[] = {"/usr/bin/wineboot", "--init", NULL};
    return run(false, argv) == 0 && exists(path);
}

/* ---- the record: PREFIX/nexus-gfx.conf, lines "renderer=NAME" and "app NAME.exe=NAME" ---- */
struct record { char renderer[16]; char apps[64][2][128]; int count; };
static void record_path(char* path, size_t size) { snprintf(path, size, "%s/nexus-gfx.conf", prefix); }
static void record_load(struct record* r) {
    memset(r, 0, sizeof(*r)); strcpy(r->renderer, "wined3d");
    char path[PATH_MAX], line[400]; record_path(path, sizeof(path)); FILE* f = fopen(path, "re"); if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "renderer=", 9) && (!strcmp(line + 9, "dxvk") || !strcmp(line + 9, "wined3d"))) strcpy(r->renderer, line + 9);
        else if (!strncmp(line, "app ", 4) && r->count < 64) {
            char* eq = strrchr(line, '='); if (!eq || eq == line + 4 || eq - (line + 4) >= 128 || strlen(eq + 1) >= 16) continue;
            *eq = 0; snprintf(r->apps[r->count][0], 128, "%s", line + 4); snprintf(r->apps[r->count][1], 128, "%s", eq + 1); r->count++;
        }
    }
    fclose(f);
}
static bool record_save(const struct record* r) {
    char path[PATH_MAX], temporary[PATH_MAX]; record_path(path, sizeof(path)); snprintf(temporary, sizeof(temporary), "%s.new", path);
    FILE* f = fopen(temporary, "we"); if (!f) return false;
    fprintf(f, "renderer=%s\n", r->renderer);
    for (int i = 0; i < r->count; i++) fprintf(f, "app %s=%s\n", r->apps[i][0], r->apps[i][1]);
    if (fclose(f)) { unlink(temporary); return false; }
    return !rename(temporary, path);
}

/* ---- DXVK's DLLs in the prefix ---- */
static bool copy_file(const char* from, const char* to) {
    int in = open(from, O_RDONLY | O_CLOEXEC), out = in < 0 ? -1 : open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); bool ok = in >= 0 && out >= 0; char buffer[65536];
    while (ok) { ssize_t n = read(in, buffer, sizeof(buffer)); if (n < 0 && errno == EINTR) continue; if (n <= 0) { ok = n == 0; break; }
        for (ssize_t done = 0; ok && done < n; ) { ssize_t w = write(out, buffer + done, (size_t)(n - done)); if (w < 0 && errno == EINTR) continue; if (w <= 0) ok = false; else done += w; } }
    if (in >= 0) close(in);
    if (out >= 0 && close(out)) ok = false;
    if (!ok && out >= 0) unlink(to);
    return ok;
}
static bool is_ours(const char* target, const char* source) {   /* our link, or our copy (same size as DXVK's file and not Wine's placeholder) */
    char link[PATH_MAX]; ssize_t n = readlink(target, link, sizeof(link) - 1);
    if (n > 0) { link[n] = 0; return !strcmp(link, source); }
    struct stat a, b; char backup[PATH_MAX]; snprintf(backup, sizeof(backup), "%s.wined3d", target);
    return !stat(target, &a) && !stat(source, &b) && a.st_size == b.st_size && exists(backup);
}
static bool dxvk_place(void) {
    for (unsigned a = 0; a < 2; a++) for (unsigned i = 0; i < DLL_COUNT; i++) {
        char source[PATH_MAX], target[PATH_MAX], backup[PATH_MAX];
        snprintf(source, sizeof(source), "%s/%s/%s.dll", dxvk_dir, ARCHES[a].dxvk, DLLS[i]);
        snprintf(target, sizeof(target), "%s/drive_c/windows/%s/%s.dll", prefix, ARCHES[a].windows, DLLS[i]); snprintf(backup, sizeof(backup), "%s.wined3d", target);
        if (is_ours(target, source)) continue;
        if (exists(target)) { if (exists(backup)) unlink(target); else if (rename(target, backup)) { fprintf(stderr, "winegfx: cannot keep %s: %s\n", target, strerror(errno)); return false; } }
        if (symlink(source, target) && !copy_file(source, target)) {
            fprintf(stderr, "winegfx: cannot place %s: %s\n", target, strerror(errno));
            if (exists(backup)) rename(backup, target);
            return false;
        }
    }
    return true;
}
static void dxvk_remove(void) {
    for (unsigned a = 0; a < 2; a++) for (unsigned i = 0; i < DLL_COUNT; i++) {
        char source[PATH_MAX], target[PATH_MAX], backup[PATH_MAX];
        snprintf(source, sizeof(source), "%s/%s/%s.dll", dxvk_dir, ARCHES[a].dxvk, DLLS[i]);
        snprintf(target, sizeof(target), "%s/drive_c/windows/%s/%s.dll", prefix, ARCHES[a].windows, DLLS[i]); snprintf(backup, sizeof(backup), "%s.wined3d", target);
        if (!exists(backup)) continue;   /* never placed here */
        unlink(target);
        if (rename(backup, target)) fprintf(stderr, "winegfx: cannot restore %s: %s\n", target, strerror(errno));
    }
}
static bool dxvk_placed(void) {
    for (unsigned a = 0; a < 2; a++) for (unsigned i = 0; i < DLL_COUNT; i++) {
        char source[PATH_MAX], target[PATH_MAX];
        snprintf(source, sizeof(source), "%s/%s/%s.dll", dxvk_dir, ARCHES[a].dxvk, DLLS[i]); snprintf(target, sizeof(target), "%s/drive_c/windows/%s/%s.dll", prefix, ARCHES[a].windows, DLLS[i]);
        if (!is_ours(target, source)) return false;
    }
    return true;
}

/* ---- the load order in the registry: key = "" (every program) or a program's file name ---- */
static bool registry_set(const char* app, const char* order) {   /* order NULL: remove the values */
    char key[400]; bool ok = true;
    if (app[0]) snprintf(key, sizeof(key), "HKCU\\Software\\Wine\\AppDefaults\\%s\\DllOverrides", app); else snprintf(key, sizeof(key), "HKCU\\Software\\Wine\\DllOverrides");
    for (unsigned i = 0; i < DLL_COUNT; i++) {
        char* add[] = {WINE, "reg", "add", key, "/v", (char*)DLLS[i], "/t", "REG_SZ", "/d", (char*)order, "/f", NULL};
        char* del[] = {WINE, "reg", "delete", key, "/v", (char*)DLLS[i], "/f", NULL};
        int status = run(false, order ? add : del);
        if (order ? status != 0 : status < 0) ok = false;   /* deleting a value that is not there is fine */
    }
    return ok;
}
static bool valid_app(const char* name) {
    size_t n = strlen(name); if (n < 5 || n > 100 || strcasecmp(name + n - 4, ".exe")) return false;
    for (const char* p = name; *p; p++) if (*p == '\\' || *p == '/' || *p == '=' || *p == '"' || (unsigned char)*p < 32) return false;
    return true;
}

/* Vulkan on the host's GPU: the Venus driver is installed and the virtio GPU has the Venus capability set (the launcher's
   --vulkan mode). Asked the way Mesa asks: DRM_IOCTL_VIRTGPU_GET_CAPS for set 4 on the render node. */
static bool venus_active(void) {
    struct { uint32_t cap_set_id, cap_set_ver; uint64_t addr; uint32_t size, pad; } get; static uint32_t caps[64];
    if (access("/usr/share/vulkan/icd.d/virtio_icd.json", R_OK) || access("/usr/lib/x86_64-linux-gnu/libvulkan_virtio.so", R_OK)) return false;
    int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC); if (fd < 0) return false;
    memset(&get, 0, sizeof(get)); get.cap_set_id = 4; get.addr = (uint64_t)(uintptr_t)caps; get.size = sizeof(caps);
    bool ok = !ioctl(fd, _IOWR('d', 0x49, get), &get); close(fd); return ok;
}
static int status(void) {
    struct record r; record_load(&r); char version[64], path[PATH_MAX]; dxvk_version(version, sizeof(version));
    bool have_dxvk = dxvk_installed(), have_vulkan = !access("/usr/share/vulkan/icd.d/lvp_icd.json", R_OK) && !access("/usr/lib/x86_64-linux-gnu/libvulkan_lvp.so", R_OK);
    bool virgl = !access("/dev/dri/renderD128", R_OK | W_OK), have_gl = !access("/usr/lib/x86_64-linux-gnu/libEGL.so.1", R_OK);
    snprintf(path, sizeof(path), "%s/system.reg", prefix); bool created = exists(path), placed = created && dxvk_placed();
    const char* effective = !strcmp(r.renderer, "dxvk") && placed ? "dxvk" : "wined3d";
    printf("prefix: %s%s\n", prefix, created ? "" : " (not created yet)");
    printf("Direct3D 8-11: %s%s\n", effective, !strcmp(effective, "dxvk") ? " (DXVK on Vulkan)" : " (Wine's Direct3D on OpenGL)");
    if (strcmp(effective, r.renderer)) printf("  note: dxvk was chosen but its files are no longer in the prefix (run: winegfx dxvk)\n");
    printf("OpenGL: %s\n", !have_gl ? "not installed (gpu_userland.py)" : virgl ? "virgl (host GPU; the launcher runs with --gpu)" : "llvmpipe (CPU)");
    bool venus = venus_active();
    printf("Vulkan: %s\n", venus ? "venus (host GPU; the launcher runs with --vulkan)" : have_vulkan ? "lavapipe (CPU)" : "not installed (gamegfx_install.py)");
    if (have_dxvk) printf("DXVK: %s in %s\n", version, dxvk_dir); else printf("DXVK: not installed (gamegfx_install.py)\n");
    for (int i = 0; i < r.count; i++) printf("program %s: %s\n", r.apps[i][0], r.apps[i][1]);
    printf("[64] WINEGFX renderer=%s chosen=%s opengl=%s vulkan=%s dxvk=%s apps=%d\n", effective, r.renderer, !have_gl ? "none" : virgl ? "virgl" : "llvmpipe", venus ? "venus" : have_vulkan ? "lavapipe" : "none",
           have_dxvk ? version : "none", r.count);
    return 0;
}
static int need_dxvk(void) {
    if (!dxvk_installed()) { fprintf(stderr, "winegfx: DXVK is not installed in %s (arch/x86_64/gamegfx_install.py)\n", dxvk_dir); return 1; }
    if (access("/usr/share/vulkan/icd.d/lvp_icd.json", R_OK) && access("/usr/share/vulkan/icd.d/virtio_icd.json", R_OK)) { fprintf(stderr, "winegfx: no Vulkan driver is installed (arch/x86_64/gamegfx_install.py)\n"); return 1; }
    return 0;
}
static int choose(const char* renderer) {
    struct record r; bool dxvk = !strcmp(renderer, "dxvk");
    if (dxvk && need_dxvk()) return 1;
    if (!prefix_ready()) { fprintf(stderr, "winegfx: no Wine prefix at %s\n", prefix); return 1; }
    record_load(&r);
    if (dxvk) {
        if (!dxvk_place()) return 1;
        if (!registry_set("", "native,builtin")) { fprintf(stderr, "winegfx: could not set the load order (wine reg add failed)\n"); return 1; }
    } else {
        if (!registry_set("", NULL)) { fprintf(stderr, "winegfx: could not reset the load order (wine reg delete failed)\n"); return 1; }
        bool app_dxvk = false; for (int i = 0; i < r.count; i++) if (!strcmp(r.apps[i][1], "dxvk")) app_dxvk = true;
        if (!app_dxvk) dxvk_remove();   /* a program that keeps DXVK still needs the files */
    }
    strcpy(r.renderer, renderer);
    if (!record_save(&r)) { fprintf(stderr, "winegfx: cannot write the record in %s: %s\n", prefix, strerror(errno)); return 1; }
    printf("Direct3D 8-11 of %s now use %s.\n", prefix, dxvk ? "DXVK (Vulkan)" : "wined3d (OpenGL)");
    return status();
}
static int choose_app(const char* name, const char* renderer) {
    struct record r; bool dxvk = !strcmp(renderer, "dxvk"), reset = !strcmp(renderer, "default");
    if (!valid_app(name)) { fprintf(stderr, "winegfx: \"%s\" is not a program file name such as game.exe\n", name); return 2; }
    if (dxvk && need_dxvk()) return 1;
    if (!prefix_ready()) { fprintf(stderr, "winegfx: no Wine prefix at %s\n", prefix); return 1; }
    record_load(&r);
    if (dxvk && !dxvk_place()) return 1;
    if (!registry_set(name, reset ? NULL : dxvk ? "native,builtin" : "builtin")) { fprintf(stderr, "winegfx: could not set the load order of %s\n", name); return 1; }
    int at = -1; for (int i = 0; i < r.count; i++) if (!strcasecmp(r.apps[i][0], name)) at = i;
    if (reset) { if (at >= 0) { memmove(&r.apps[at], &r.apps[at + 1], (size_t)(r.count - at - 1) * sizeof(r.apps[0])); r.count--; } }
    else {
        if (at < 0) { if (r.count == 64) { fprintf(stderr, "winegfx: too many per-program choices (64)\n"); return 1; } at = r.count++; snprintf(r.apps[at][0], 128, "%s", name); }
        snprintf(r.apps[at][1], 128, "%s", renderer);
    }
    if (!record_save(&r)) { fprintf(stderr, "winegfx: cannot write the record in %s: %s\n", prefix, strerror(errno)); return 1; }
    printf("%s: %s\n", name, reset ? "follows the prefix again" : dxvk ? "DXVK (Vulkan)" : "wined3d (OpenGL)");
    return 0;
}
static int run_once(const char* renderer, char** program) {
    bool dxvk = !strcmp(renderer, "dxvk"); char overrides[1024]; const char* old = getenv("WINEDLLOVERRIDES");
    if (dxvk) { if (need_dxvk()) return 1; if (!prefix_ready() || !dxvk_place()) return 1; }
    snprintf(overrides, sizeof(overrides), "%s%sd3d8,d3d9,d3d10core,d3d11,dxgi=%s", old && old[0] ? old : "", old && old[0] ? ";" : "", dxvk ? "n,b" : "b");
    if (setenv("WINEDLLOVERRIDES", overrides, 1)) return 1;
    int count = 0; while (program[count]) count++;
    char** argv = calloc((size_t)count + 2, sizeof(*argv)); if (!argv) return 1;
    argv[0] = WINE; for (int i = 0; i < count; i++) argv[i + 1] = program[i];
    execv(WINE, argv); perror(WINE); return 127;
}
static int usage(void) {
    fputs("usage: winegfx [status]\n       winegfx wined3d|dxvk\n       winegfx app NAME.exe wined3d|dxvk|default\n       winegfx run wined3d|dxvk PROGRAM [ARGS...]\n"
          "Which renderer Direct3D 8-11 use for Windows programs: wined3d (OpenGL, the default) or dxvk (Vulkan, on the CPU here).\n", stderr);
    return 2;
}
int main(int argc, char** argv) {
    const char *given = getenv("WINEPREFIX"), *home = getenv("HOME"), *other = getenv("WINEGFX_DXVK");
    if (other && other[0] == '/') dxvk_dir = other;
    if (given && given[0] == '/') snprintf(prefix, sizeof(prefix), "%s", given); else snprintf(prefix, sizeof(prefix), "%s/.wine", home && home[0] == '/' ? home : "/home/nexus");
    if (argc == 1 || (argc == 2 && !strcmp(argv[1], "status"))) return status();
    if (argc == 2 && (!strcmp(argv[1], "wined3d") || !strcmp(argv[1], "dxvk"))) return choose(argv[1]);
    if (argc == 4 && !strcmp(argv[1], "app") && (!strcmp(argv[3], "wined3d") || !strcmp(argv[3], "dxvk") || !strcmp(argv[3], "default"))) return choose_app(argv[2], argv[3]);
    if (argc >= 4 && !strcmp(argv[1], "run") && (!strcmp(argv[2], "wined3d") || !strcmp(argv[2], "dxvk"))) return run_once(argv[2], argv + 3);
    return usage();
}
