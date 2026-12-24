/* Text Editor (aurora-app textedit [FILE...]): tabs, encodings, line endings, find and replace.
 * Documents are kept as UTF-8 with "\n" line ends; each remembers how its file was written and is saved the same way:
 *   encodings   UTF-8, UTF-8 with BOM, UTF-16 LE/BE (with BOM), ISO-8859-1 (bytes that are not UTF-8 open as Latin-1)
 *   line ends   LF, CRLF, CR (the majority in the file; LF for new documents)
 * Ctrl+E changes the encoding, Ctrl+L the line ends (or click them in the status bar); saving refuses characters the
 * encoding cannot hold. Keys: Ctrl+T new tab, Ctrl+W close (twice for unsaved changes), Ctrl+Tab / Ctrl+PgDn next tab,
 * Ctrl+Shift+Tab / Ctrl+PgUp previous, Ctrl+O open, Ctrl+S save, Ctrl+Shift+S save as, Ctrl+F find, Ctrl+G next,
 * Ctrl+R replace all. Files are written to a temporary file and renamed (fsync first). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include "aurora_apps2.h"
#include "../../kernel/window.h"
#include "../../kernel/appui.h"
#include "../../kernel/macui.h"

#define TABS 16
#define MAX_FILE (32u << 20)
enum enc { E_UTF8, E_UTF8_BOM, E_UTF16LE, E_UTF16BE, E_LATIN1, E_COUNT };
enum eol { L_LF, L_CRLF, L_CR, L_COUNT };
static const char* const ENC_NAME[] = {"UTF-8", "UTF-8 with BOM", "UTF-16 LE", "UTF-16 BE", "ISO-8859-1"};
static const char* const EOL_NAME[] = {"LF", "CRLF", "CR"};
struct doc { char* text; size_t len, cap, cursor; int top, left; char path[PATH_MAX]; enum enc enc; enum eol eol; bool dirty, close_armed; };
static struct doc docs[TABS]; static int count, cur;
static char message[256];
enum { P_NONE, P_OPEN, P_SAVEAS, P_FIND, P_REPLACE_WHAT, P_REPLACE_WITH };
static int prompt; static char input[PATH_MAX], find_text[256], replace_what[256];
static int view_rows = 20, view_cols = 80;

static bool reserve(struct doc* d, size_t n) {
    if (n + 1 <= d->cap) return true;
    size_t cap = d->cap ? d->cap : 4096; while (cap < n + 1) cap *= 2;
    char* m = realloc(d->text, cap); if (!m) return false; d->text = m; d->cap = cap; return true;
}
static size_t put_utf8(char* out, uint32_t c) {
    if (c < 0x80) { out[0] = (char)c; return 1; }
    if (c < 0x800) { out[0] = (char)(0xC0 | c >> 6); out[1] = (char)(0x80 | (c & 63)); return 2; }
    if (c < 0x10000) { out[0] = (char)(0xE0 | c >> 12); out[1] = (char)(0x80 | ((c >> 6) & 63)); out[2] = (char)(0x80 | (c & 63)); return 3; }
    out[0] = (char)(0xF0 | c >> 18); out[1] = (char)(0x80 | ((c >> 12) & 63)); out[2] = (char)(0x80 | ((c >> 6) & 63)); out[3] = (char)(0x80 | (c & 63)); return 4;
}
static int seq_len(const unsigned char* p, size_t n) {   /* a valid UTF-8 sequence's length, or 0 */
    if (!n) return 0; unsigned c = p[0];
    if (c < 0x80) return 1;
    int k = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
    if (!k || (size_t)k > n) return 0;
    for (int i = 1; i < k; i++) if ((p[i] & 0xC0) != 0x80) return 0;
    uint32_t v = k == 2 ? (c & 31) : k == 3 ? (c & 15) : (c & 7); for (int i = 1; i < k; i++) v = v << 6 | (p[i] & 63);
    if ((k == 2 && v < 0x80) || (k == 3 && v < 0x800) || (k == 4 && (v < 0x10000 || v > 0x10FFFF)) || (v >= 0xD800 && v <= 0xDFFF)) return 0;
    return k;
}
static uint32_t decode_at(const char* s, size_t n, int* used) {
    int k = seq_len((const unsigned char*)s, n); if (!k) { *used = 1; return 0xFFFD; } *used = k;
    const unsigned char* p = (const unsigned char*)s; uint32_t v = k == 1 ? p[0] : k == 2 ? (p[0] & 31) : k == 3 ? (p[0] & 15) : (p[0] & 7);
    for (int i = 1; i < k; i++) v = v << 6 | (p[i] & 63); return v;
}

/* ---------------------------------------------------------------- load and save */
static bool load(struct doc* d, const char* path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return false;
    struct stat st; if (fstat(fd, &st) || !S_ISREG(st.st_mode) || (size_t)st.st_size > MAX_FILE) { close(fd); errno = st.st_size > (off_t)MAX_FILE ? EFBIG : EINVAL; return false; }
    size_t size = (size_t)st.st_size; unsigned char* raw = malloc(size + 1); size_t got = 0;
    while (raw && got < size) { ssize_t n = read(fd, raw + got, size - got); if (n <= 0) break; got += (size_t)n; }
    close(fd); if (!raw) return false; size = got;
    enum enc enc = E_UTF8; size_t start = 0;
    if (size >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) { enc = E_UTF8_BOM; start = 3; }
    else if (size >= 2 && raw[0] == 0xFF && raw[1] == 0xFE) { enc = E_UTF16LE; start = 2; }
    else if (size >= 2 && raw[0] == 0xFE && raw[1] == 0xFF) { enc = E_UTF16BE; start = 2; }
    else { for (size_t i = 0; i < size;) { int k = seq_len(raw + i, size - i); if (!k) { enc = E_LATIN1; break; } i += (size_t)k; } }
    d->len = 0; if (!reserve(d, size * 3 + 16)) { free(raw); errno = ENOMEM; return false; }
    if (enc == E_UTF16LE || enc == E_UTF16BE) {
        for (size_t i = start; i + 1 < size; i += 2) {
            uint32_t u = enc == E_UTF16LE ? (uint32_t)(raw[i] | raw[i + 1] << 8) : (uint32_t)(raw[i] << 8 | raw[i + 1]);
            if (u >= 0xD800 && u < 0xDC00 && i + 3 < size) {
                uint32_t lo = enc == E_UTF16LE ? (uint32_t)(raw[i + 2] | raw[i + 3] << 8) : (uint32_t)(raw[i + 2] << 8 | raw[i + 3]);
                if (lo >= 0xDC00 && lo < 0xE000) { u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00); i += 2; } else u = 0xFFFD;
            } else if (u >= 0xD800 && u < 0xE000) u = 0xFFFD;
            if (!u) u = 0xFFFD;
            d->len += put_utf8(d->text + d->len, u);
        }
    } else if (enc == E_LATIN1) { for (size_t i = 0; i < size; i++) d->len += put_utf8(d->text + d->len, raw[i] ? raw[i] : 0xFFFD); }
    else { for (size_t i = start; i < size; i++) d->text[d->len++] = raw[i] ? (char)raw[i] : '?'; }
    free(raw);
    size_t lf = 0, crlf = 0, cr = 0, out = 0;   /* line ends: count, then normalize to "\n" */
    for (size_t i = 0; i < d->len; i++) {
        if (d->text[i] == '\r') { if (i + 1 < d->len && d->text[i + 1] == '\n') { crlf++; i++; } else cr++; d->text[out++] = '\n'; continue; }
        if (d->text[i] == '\n') lf++;
        d->text[out++] = d->text[i];
    }
    d->len = out; d->text[d->len] = 0;
    d->eol = crlf > lf && crlf >= cr ? L_CRLF : cr > lf && cr > crlf ? L_CR : L_LF; d->enc = enc;
    d->cursor = 0; d->top = d->left = 0; d->dirty = false; snprintf(d->path, sizeof(d->path), "%s", path);
    return true;
}
static bool save(struct doc* d, const char* path) {
    size_t cap = d->len * 4 + 16; unsigned char* out = malloc(cap); size_t n = 0; if (!out) { errno = ENOMEM; return false; }
    if (d->enc == E_UTF8_BOM) { out[n++] = 0xEF; out[n++] = 0xBB; out[n++] = 0xBF; }
    if (d->enc == E_UTF16LE) { out[n++] = 0xFF; out[n++] = 0xFE; } else if (d->enc == E_UTF16BE) { out[n++] = 0xFE; out[n++] = 0xFF; }
    for (size_t i = 0; i < d->len;) {
        int used; uint32_t c = decode_at(d->text + i, d->len - i, &used); i += (size_t)used;
        uint32_t units[2]; int count_units = 0;
        if (c == '\n') {
            if (d->eol == L_CRLF) { units[0] = '\r'; units[1] = '\n'; count_units = 2; } else { units[0] = d->eol == L_CR ? '\r' : '\n'; count_units = 1; }
        } else { units[0] = c; count_units = 1; }
        for (int u = 0; u < count_units; u++) {
            uint32_t v = units[u];
            if (d->enc == E_UTF8 || d->enc == E_UTF8_BOM) n += put_utf8((char*)out + n, v);
            else if (d->enc == E_LATIN1) { if (v > 0xFF) { free(out); snprintf(message, sizeof(message), "ISO-8859-1 cannot hold U+%04X: choose another encoding (Ctrl+E).", (unsigned)v); errno = EILSEQ; return false; } out[n++] = (unsigned char)v; }
            else {
                uint16_t w[2]; int k = 1; if (v >= 0x10000) { v -= 0x10000; w[0] = (uint16_t)(0xD800 + (v >> 10)); w[1] = (uint16_t)(0xDC00 + (v & 0x3FF)); k = 2; } else w[0] = (uint16_t)v;
                for (int j = 0; j < k; j++) { if (d->enc == E_UTF16LE) { out[n++] = (unsigned char)w[j]; out[n++] = (unsigned char)(w[j] >> 8); } else { out[n++] = (unsigned char)(w[j] >> 8); out[n++] = (unsigned char)w[j]; } }
            }
        }
    }
    char temp[PATH_MAX + 16]; snprintf(temp, sizeof(temp), "%s.%d.tmp", path, (int)getpid());
    int fd = open(temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644); bool ok = fd >= 0; size_t done = 0;
    while (ok && done < n) { ssize_t w = write(fd, out + done, n - done); if (w <= 0) ok = false; else done += (size_t)w; }
    if (ok && fsync(fd)) ok = false; if (fd >= 0 && close(fd)) ok = false;
    int e = errno; free(out);
    struct stat old; if (ok && !stat(path, &old)) chmod(temp, old.st_mode & 07777);
    if (!ok || rename(temp, path)) { e = errno; unlink(temp); errno = e; return false; }
    if (path != d->path) snprintf(d->path, sizeof(d->path), "%s", path);   /* (not onto itself) */
    d->dirty = false;
    printf("[64] AURORA TEXTEDIT SAVED path=%s encoding=%s eol=%s bytes=%zu\n", d->path, ENC_NAME[d->enc], EOL_NAME[d->eol], n); fflush(stdout);
    return true;
}
static const char* name_of(const struct doc* d) { if (!d->path[0]) return "Untitled"; const char* s = strrchr(d->path, '/'); return s ? s + 1 : d->path; }
static int lines_of(const struct doc* d) { int n = 1; for (size_t i = 0; i < d->len; i++) if (d->text[i] == '\n') n++; return n; }
static void title(void) { char t[300]; snprintf(t, sizeof(t), "%s%s - Text Editor", name_of(&docs[cur]), docs[cur].dirty ? " (edited)" : ""); aurora_app_set_title(t); }
static int new_tab(const char* path) {
    if (count >= TABS) { snprintf(message, sizeof(message), "At most %d tabs.", TABS); return -1; }
    struct doc* d = &docs[count]; memset(d, 0, sizeof(*d)); if (!reserve(d, 1)) return -1; d->text[0] = 0;
    if (path) {
        char real[PATH_MAX]; const char* use = realpath(path, real) ? real : path;
        if (!load(d, use)) {
            if (errno == ENOENT) { snprintf(d->path, sizeof(d->path), "%s", use); snprintf(message, sizeof(message), "New file %.200s", use); }
            else { snprintf(message, sizeof(message), "Cannot open %.150s: %s", use, strerror(errno)); free(d->text); return -1; }
        } else snprintf(message, sizeof(message), "Opened %.200s", name_of(d));
    }
    cur = count++;
    printf("[64] AURORA TEXTEDIT OPENED tab=%d tabs=%d path=%s encoding=%s eol=%s lines=%d\n", cur + 1, count, d->path[0] ? d->path : "-", ENC_NAME[d->enc], EOL_NAME[d->eol], lines_of(d));
    fflush(stdout); title(); return cur;
}
static void switch_tab(int to) { if (!count) return; cur = (to % count + count) % count; prompt = P_NONE; title(); printf("[64] AURORA TEXTEDIT TAB %d of %d %s\n", cur + 1, count, name_of(&docs[cur])); fflush(stdout); }
static void close_tab(void) {
    struct doc* d = &docs[cur];
    if (d->dirty && !d->close_armed) { d->close_armed = true; snprintf(message, sizeof(message), "%s has unsaved changes: Ctrl+S saves, Ctrl+W again discards them.", name_of(d)); return; }
    free(d->text); memmove(&docs[cur], &docs[cur + 1], (size_t)(count - cur - 1) * sizeof(*docs)); count--;
    printf("[64] AURORA TEXTEDIT CLOSED tabs=%d\n", count); fflush(stdout);
    if (!count) { window_destroy(0); return; }
    if (cur >= count) cur = count - 1; title();
}

/* ---------------------------------------------------------------- editing */
static size_t line_start(const struct doc* d, size_t at) { while (at && d->text[at - 1] != '\n') at--; return at; }
static size_t line_end(const struct doc* d, size_t at) { while (at < d->len && d->text[at] != '\n') at++; return at; }
static int column(const struct doc* d, size_t at) { int c = 0; for (size_t i = line_start(d, at); i < at;) { int u; decode_at(d->text + i, d->len - i, &u); i += (size_t)u; c++; } return c; }
static size_t at_column(const struct doc* d, size_t start, int col) { size_t i = start; while (col-- > 0 && i < d->len && d->text[i] != '\n') { int u; decode_at(d->text + i, d->len - i, &u); i += (size_t)u; } return i; }
static int line_number(const struct doc* d, size_t at) { int n = 0; for (size_t i = 0; i < at; i++) if (d->text[i] == '\n') n++; return n; }
static void insert(struct doc* d, const char* s, size_t n) {
    if (!reserve(d, d->len + n)) { snprintf(message, sizeof(message), "Out of memory."); return; }
    memmove(d->text + d->cursor + n, d->text + d->cursor, d->len - d->cursor + 1); memcpy(d->text + d->cursor, s, n); d->len += n; d->cursor += n;
    if (!d->dirty) { d->dirty = true; title(); } d->close_armed = false;
}
static void erase(struct doc* d, size_t from, size_t to) {
    if (from >= to || to > d->len) return; memmove(d->text + from, d->text + to, d->len - to + 1); d->len -= to - from; d->cursor = from;
    if (!d->dirty) { d->dirty = true; title(); } d->close_armed = false;
}
static size_t prev_char(const struct doc* d, size_t at) { if (!at) return 0; at--; while (at && ((unsigned char)d->text[at] & 0xC0) == 0x80) at--; return at; }
static size_t next_char(const struct doc* d, size_t at) { if (at >= d->len) return d->len; int u; decode_at(d->text + at, d->len - at, &u); return at + (size_t)u; }
static bool find_from(struct doc* d, size_t from) {
    size_t n = strlen(find_text); if (!n || n > d->len) return false;
    for (int pass = 0; pass < 2; pass++) for (size_t i = pass ? 0 : from; i + n <= d->len && (!pass || i < from); i++)
        if (!memcmp(d->text + i, find_text, n)) { d->cursor = i; printf("[64] AURORA TEXTEDIT FOUND at=%zu line=%d\n", i, line_number(d, i) + 1); fflush(stdout); return true; }
    snprintf(message, sizeof(message), "\"%.100s\" was not found.", find_text); return false;
}
static void replace_all(struct doc* d, const char* with) {
    size_t n = strlen(replace_what), m = strlen(with), done = 0; if (!n) return;
    for (size_t i = 0; i + n <= d->len;) {
        if (memcmp(d->text + i, replace_what, n)) { i++; continue; }
        if (m > n && !reserve(d, d->len + m - n)) break;
        memmove(d->text + i + m, d->text + i + n, d->len - i - n + 1); memcpy(d->text + i, with, m); d->len = d->len + m - n; i += m; done++;
    }
    if (done) { d->dirty = true; title(); } if (d->cursor > d->len) d->cursor = d->len;
    snprintf(message, sizeof(message), "Replaced %zu occurrences.", done); printf("[64] AURORA TEXTEDIT REPLACED count=%zu\n", done); fflush(stdout);
}
static void cycle_encoding(void) { struct doc* d = &docs[cur]; d->enc = (d->enc + 1) % E_COUNT; d->dirty = true; title(); snprintf(message, sizeof(message), "Encoding: %s (saved that way).", ENC_NAME[d->enc]); printf("[64] AURORA TEXTEDIT ENCODING %s\n", ENC_NAME[d->enc]); fflush(stdout); }
static void cycle_eol(void) { struct doc* d = &docs[cur]; d->eol = (d->eol + 1) % L_COUNT; d->dirty = true; title(); snprintf(message, sizeof(message), "Line endings: %s.", EOL_NAME[d->eol]); printf("[64] AURORA TEXTEDIT EOL %s\n", EOL_NAME[d->eol]); fflush(stdout); }
static void start_prompt(int kind, const char* initial) { prompt = kind; snprintf(input, sizeof(input), "%s", initial ? initial : ""); }
static void finish_prompt(void) {
    struct doc* d = &docs[cur]; int kind = prompt; prompt = P_NONE;
    if (kind == P_OPEN && input[0]) new_tab(input);
    else if (kind == P_SAVEAS && input[0]) { if (!save(d, input)) { if (errno != EILSEQ) snprintf(message, sizeof(message), "Cannot save: %s", strerror(errno)); } else { snprintf(message, sizeof(message), "Saved %.200s", d->path); title(); } }
    else if (kind == P_FIND) { snprintf(find_text, sizeof(find_text), "%s", input); find_from(d, d->cursor); }
    else if (kind == P_REPLACE_WHAT) { snprintf(replace_what, sizeof(replace_what), "%s", input); start_prompt(P_REPLACE_WITH, ""); }
    else if (kind == P_REPLACE_WITH) replace_all(d, input);
}
static void do_save(bool as) {
    struct doc* d = &docs[cur];
    if (as || !d->path[0]) { char initial[PATH_MAX]; const char* h = getenv("HOME"); snprintf(initial, sizeof(initial), "%s", d->path[0] ? d->path : h ? h : "/home/nexus"); if (!d->path[0]) strncat(initial, "/Untitled.txt", sizeof(initial) - strlen(initial) - 1); start_prompt(P_SAVEAS, initial); return; }
    if (!save(d, d->path)) { if (errno != EILSEQ) snprintf(message, sizeof(message), "Cannot save: %s", strerror(errno)); } else { snprintf(message, sizeof(message), "Saved."); title(); }
}
static bool key_hook(uint32_t sym, uint32_t ch, unsigned mods) {
    if (!count) return false;
    struct doc* d = &docs[cur]; bool ctrl = mods & AURORA_APP_CTRL, shift = mods & AURORA_APP_SHIFT;
    if (prompt) {
        if (sym == XKB_KEY_Escape) { prompt = P_NONE; return true; }
        if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { finish_prompt(); return true; }
        if (sym == XKB_KEY_BackSpace) { size_t n = strlen(input); while (n && ((unsigned char)input[n - 1] & 0xC0) == 0x80) n--; if (n) input[n - 1] = 0; return true; }
        if (ch >= 32 && !ctrl) { char u[4]; size_t k = put_utf8(u, ch), n = strlen(input); if (n + k < sizeof(input)) { memcpy(input + n, u, k); input[n + k] = 0; } return true; }
        return true;
    }
    if (ctrl) {
        if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab) { switch_tab(cur + (shift || sym == XKB_KEY_ISO_Left_Tab ? -1 : 1)); return true; }
        if (sym == XKB_KEY_Page_Down) { switch_tab(cur + 1); return true; }
        if (sym == XKB_KEY_Page_Up) { switch_tab(cur - 1); return true; }
        switch (sym) {
        case XKB_KEY_t: case XKB_KEY_T: new_tab(NULL); return true;
        case XKB_KEY_w: case XKB_KEY_W: close_tab(); return true;
        case XKB_KEY_o: case XKB_KEY_O: { char initial[PATH_MAX]; const char* h = getenv("HOME"); snprintf(initial, sizeof(initial), "%s/", h ? h : "/home/nexus"); start_prompt(P_OPEN, initial); return true; }
        case XKB_KEY_s: case XKB_KEY_S: do_save(shift); return true;
        case XKB_KEY_f: case XKB_KEY_F: start_prompt(P_FIND, find_text); return true;
        case XKB_KEY_g: case XKB_KEY_G: if (find_text[0]) find_from(d, next_char(d, d->cursor)); return true;
        case XKB_KEY_r: case XKB_KEY_R: case XKB_KEY_h: case XKB_KEY_H: start_prompt(P_REPLACE_WHAT, ""); return true;
        case XKB_KEY_e: case XKB_KEY_E: cycle_encoding(); return true;
        case XKB_KEY_l: case XKB_KEY_L: cycle_eol(); return true;
        case XKB_KEY_Home: d->cursor = 0; return true;
        case XKB_KEY_End: d->cursor = d->len; return true;
        }
        return true;
    }
    switch (sym) {
    case XKB_KEY_Left: d->cursor = prev_char(d, d->cursor); return true;
    case XKB_KEY_Right: d->cursor = next_char(d, d->cursor); return true;
    case XKB_KEY_Home: d->cursor = line_start(d, d->cursor); return true;
    case XKB_KEY_End: d->cursor = line_end(d, d->cursor); return true;
    case XKB_KEY_Up: case XKB_KEY_Down: case XKB_KEY_Page_Up: case XKB_KEY_Page_Down: {
        int col = column(d, d->cursor), steps = sym == XKB_KEY_Page_Up || sym == XKB_KEY_Page_Down ? view_rows - 1 : 1; bool up = sym == XKB_KEY_Up || sym == XKB_KEY_Page_Up;
        size_t start = line_start(d, d->cursor);
        for (int i = 0; i < steps; i++) { if (up) { if (!start) break; start = line_start(d, start - 1); } else { size_t e = line_end(d, start); if (e >= d->len) break; start = e + 1; } }
        d->cursor = at_column(d, start, col); return true; }
    case XKB_KEY_BackSpace: if (d->cursor) erase(d, prev_char(d, d->cursor), d->cursor); return true;
    case XKB_KEY_Delete: if (d->cursor < d->len) erase(d, d->cursor, next_char(d, d->cursor)); return true;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: insert(d, "\n", 1); return true;
    case XKB_KEY_Tab: insert(d, "\t", 1); return true;
    case XKB_KEY_Escape: message[0] = 0; return true;
    }
    if (ch >= 32 && ch != 127) { char u[4]; insert(d, u, put_utf8(u, ch)); return true; }
    return false;
}

/* ---------------------------------------------------------------- drawing */
#define TABBAR 32
#define STATUS 26
#define GUTTER 52
static void draw_cell_text(int x, int y, const char* s, size_t n, int max_cols, int skip) {   /* one 8-pixel cell per character */
    int col = 0;
    for (size_t i = 0; i < n && col < skip + max_cols;) {
        int u; uint32_t c = decode_at(s + i, n - i, &u);
        if (c == '\t') { int to = (col / 4 + 1) * 4; col = to; i += (size_t)u; continue; }
        if (col >= skip) {
            int px = x + (col - skip) * 8;
            if (c < 128 && c >= 32) ui_cell_glyph(px, y, (uint8_t)c, APPUI_TEXT, APPUI_BG);
            else if (c >= 128) ui_text_n(px, y, s + i, u, UF_UI, APPUI_TEXT);
        }
        col++; i += (size_t)u;
    }
}
static void draw(int id, int a, int b, int c, int dd) {
    (void)a; (void)b; (void)c; (void)dd; int x, y, w, h; window_content_px(id, &x, &y, &w, &h); appui_px_fill(x, y, w, h, APPUI_BG);
    if (!count) return;
    appui_px_fill(x, y, w, TABBAR, APPUI_SIDEBAR);   /* the tab bar */
    int tw = count ? (w - 40) / count : w; if (tw > 220) tw = 220;
    for (int i = 0; i < count; i++) {
        int tx = x + i * tw; if (i == cur) appui_px_card(tx + 2, y + 3, tw - 4, TABBAR - 6, 6, APPUI_PANEL);
        char label[120]; snprintf(label, sizeof(label), "%s%s", docs[i].dirty ? "* " : "", name_of(&docs[i]));
        while (label[0] && appui_px_text_w(label, APPUI_F_SMALL) > tw - 16) label[strlen(label) - 1] = 0;
        appui_px_text_c(tx + tw / 2, y + 9, label, APPUI_F_SMALL, i == cur ? APPUI_TEXT : APPUI_SUBTLE);
    }
    appui_px_text_c(x + w - 20, y + 7, "+", APPUI_F_BOLD, APPUI_SUBTLE);
    struct doc* d = &docs[cur];
    int ty = y + TABBAR + 4, th = h - TABBAR - STATUS - 6; view_rows = th / 18; if (view_rows < 1) view_rows = 1; view_cols = (w - GUTTER - 12) / 8; if (view_cols < 1) view_cols = 1;
    int line = line_number(d, d->cursor), col = column(d, d->cursor);
    if (line < d->top) d->top = line; if (line >= d->top + view_rows) d->top = line - view_rows + 1;
    if (col < d->left) d->left = col; if (col >= d->left + view_cols) d->left = col - view_cols + 1;
    size_t at = 0; for (int l = 0; l < d->top && at < d->len; at++) if (d->text[at] == '\n') l++;
    for (int r = 0; r < view_rows; r++) {
        if (at > d->len || (at == d->len && r > 0 && (d->len == 0 || d->text[d->len - 1] != '\n'))) break;
        size_t end = line_end(d, at); int ly = ty + r * 18; char number[16]; snprintf(number, sizeof(number), "%d", d->top + r + 1);
        appui_px_text_r(x + GUTTER - 10, ly + 1, number, APPUI_F_SMALL, APPUI_FAINT);
        draw_cell_text(x + GUTTER, ly, d->text + at, end - at, view_cols, d->left);
        if (d->top + r == line) {   /* the caret: tabs count to the next multiple of 4 */
            int vc = 0; for (size_t i = at; i < d->cursor;) { int u; uint32_t cc = decode_at(d->text + i, d->len - i, &u); vc = cc == '\t' ? (vc / 4 + 1) * 4 : vc + 1; i += (size_t)u; }
            if (vc >= d->left && vc < d->left + view_cols) appui_px_fill(x + GUTTER + (vc - d->left) * 8, ly + 1, 2, 16, APPUI_ACCENT);
        }
        if (end >= d->len) break; at = end + 1;
    }
    appui_px_vsep(x + GUTTER - 4, ty, th);
    int sy = y + h - STATUS; appui_px_sep(x, sy, w);
    if (prompt) {
        static const char* const label[] = {"", "Open: ", "Save as: ", "Find: ", "Replace: ", "Replace with: "};
        char line_text[PATH_MAX + 32]; snprintf(line_text, sizeof(line_text), "%s%s", label[prompt], input);
        appui_px_text(x + 10, sy + 5, line_text, APPUI_F_SMALL, APPUI_TEXT); appui_px_fill(x + 10 + appui_px_text_w(line_text, APPUI_F_SMALL) + 1, sy + 5, 2, 15, APPUI_ACCENT);
        return;
    }
    char pos[64]; snprintf(pos, sizeof(pos), "Ln %d, Col %d", line + 1, col + 1);
    appui_px_text(x + 10, sy + 5, pos, APPUI_F_SMALL, APPUI_SUBTLE);
    appui_px_text(x + 120, sy + 5, message, APPUI_F_SMALL, APPUI_SUBTLE);
    appui_px_text_r(x + w - 70, sy + 5, ENC_NAME[d->enc], APPUI_F_SMALL, APPUI_TEXT);
    appui_px_text_r(x + w - 12, sy + 5, EOL_NAME[d->eol], APPUI_F_SMALL, APPUI_TEXT);
}
static void click(int id, int px, int py) {
    int x, y, w, h; window_content_px(id, &x, &y, &w, &h); px += x; py += y;
    if (!count) return;
    if (py < y + TABBAR) {
        if (px >= x + w - 36) { new_tab(NULL); return; }
        int tw = (w - 40) / count; if (tw > 220) tw = 220; int i = (px - x) / (tw > 0 ? tw : 1); if (i >= 0 && i < count) switch_tab(i); return;
    }
    if (py >= y + h - STATUS) { if (px >= x + w - 60) cycle_eol(); else if (px >= x + w - 200) cycle_encoding(); return; }
    struct doc* d = &docs[cur]; int row = (py - (y + TABBAR + 4)) / 18, col = (px - x - GUTTER + 4) / 8 + d->left; if (row < 0 || col < 0) return;
    size_t at = 0; for (int l = 0; l < d->top + row && at < d->len; at++) if (d->text[at] == '\n') l++;
    d->cursor = at_column(d, at, col);
}
static void scroll(int dir) { struct doc* d = &docs[cur]; int line = line_number(d, d->cursor); (void)line; size_t start = line_start(d, d->cursor);
    for (int i = 0; i < (dir > 0 ? dir : -dir); i++) { if (dir < 0) { if (!start) break; start = line_start(d, start - 1); } else { size_t e = line_end(d, start); if (e >= d->len) break; start = e + 1; } }
    d->cursor = start; }
static void legacy_key(int id, char k) { (void)id; (void)k; }   /* keys arrive through key_hook */
int aurora_textedit_open(int argc, char** argv) {
    for (int i = 0; i < argc; i++) new_tab(argv[i]);
    if (!count && new_tab(NULL) < 0) return -1;
    if (argc > 1) switch_tab(0);
    aurora_app_set_key_hook(key_hook); aurora_app_set_scroll(scroll);
    int id = window_create(docs[cur].path[0] ? name_of(&docs[cur]) : "Untitled", 0, 0, 110, 36, draw, legacy_key);
    if (id >= 0) { window_set_on_click(id, click); title(); }
    return id;
}
