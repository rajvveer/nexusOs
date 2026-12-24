/* Text of other programs on its way into a D-Bus message, an object path or a terminal. libdbus ends the whole daemon
 * when it is handed a string that is not valid UTF-8, and a "%.40s" or a small buffer cuts in the middle of a character:
 * every daemon that builds errors, names or reasons from a client's text passes them through utf8_clean() first. */
#ifndef NEXUS_TEXT_H
#define NEXUS_TEXT_H

/* bytes of the UTF-8 character at s (no overlong forms, no surrogates, at most U+10FFFF); 0: there is none */
static inline unsigned utf8_char(const char* s) {
    const unsigned char* p = (const unsigned char*)s;
    if (p[0] < 0x80) return p[0] != 0;
    unsigned n = p[0] >= 0xC2 && p[0] <= 0xDF ? 2 : (p[0] & 0xF0) == 0xE0 ? 3 : p[0] >= 0xF0 && p[0] <= 0xF4 ? 4 : 0;
    for (unsigned i = 1; i < n; i++) if ((p[i] & 0xC0) != 0x80) return 0;
    if ((p[0] == 0xE0 && p[1] < 0xA0) || (p[0] == 0xED && p[1] > 0x9F) || (p[0] == 0xF0 && p[1] < 0x90) || (p[0] == 0xF4 && p[1] > 0x8F)) return 0;
    return n;
}
/* drops, in place, every byte that is not part of a whole character: also a cut in the middle of the text */
static inline char* utf8_clean(char* s) {
    char* out = s;
    for (const char* in = s; *in;) { unsigned n = utf8_char(in); if (!n) in++; while (n--) *out++ = *in++; }
    *out = 0; return s;
}
/* the same, and control characters (C0, DEL, C1) become spaces: text for a terminal or a line of a reply */
static inline char* utf8_line(char* s) {
    utf8_clean(s);
    for (char* p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 || c == 0x7F) *p = ' '; else if (c == 0xC2 && (unsigned char)p[1] < 0xA0) p[0] = p[1] = ' ';
    }
    return s;
}
#endif
