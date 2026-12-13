/* Read only the header when deciding how Files should open an item. */
#ifndef AURORA_FILE_TYPES_H
#define AURORA_FILE_TYPES_H
#include "aurora_file_ops.h"
enum file_type { FILE_OTHER, FILE_DIR, FILE_ZIP, FILE_RAR, FILE_DEB, FILE_WIN,
                 FILE_NATIVE, FILE_ELF, FILE_BINARY, FILE_LINK, FILE_SPECIAL, FILE_IMAGE, FILE_APPIMAGE, FILE_MACH };
static inline const char *photo_format(const unsigned char *b,size_t n) {
    if (n>=8 && !memcmp(b,"\x89PNG\r\n\x1a\n",8)) return "PNG";
    if (n>=3 && b[0]==255 && b[1]==216 && b[2]==255) return "JPEG";
    if (n>=18 && b[0]=='B' && b[1]=='M' && !b[6] && !b[7] && !b[8] && !b[9]) return "BMP";
    return NULL;
}
static enum file_type file_header(const unsigned char *b,size_t n) {
    if (photo_format(b,n)) return FILE_IMAGE;
    if (n>=8 && (!memcmp(b,"\xcf\xfa\xed\xfe",4)||!memcmp(b,"\xce\xfa\xed\xfe",4)||
                 !memcmp(b,"\xfe\xed\xfa\xcf",4)||!memcmp(b,"\xfe\xed\xfa\xce",4))) return FILE_MACH;
    if (n>=4 && !memcmp(b,"\177ELF",4)) {
        if (n>=64 && b[4]==2 && b[5]==1 && b[6]==1 && (b[16]==2 || b[16]==3) &&
            !b[17] && b[18]==62 && !b[19] && b[52]==64 && !b[53]) {
            /* Shared objects can also be ET_DYN. Require an entry point. */
            for (int i=24;i<32;i++) if (b[i]) return !memcmp(b+8,"AI\x02",3)?FILE_APPIMAGE:FILE_NATIVE;
        }
        return FILE_ELF;
    }
    if (n>=4 && (!memcmp(b,"PK\003\004",4) || !memcmp(b,"PK\005\006",4))) return FILE_ZIP;
    if (n>=7 && !memcmp(b,"Rar!\x1a\x07",6)) return FILE_RAR;
    if (n>=21 && !memcmp(b,"!<arch>\ndebian-binary",21)) return FILE_DEB;
    if (n>=2 && b[0]=='M' && b[1]=='Z') return FILE_WIN;
    return memchr(b,0,n)?FILE_BINARY:FILE_OTHER;
}
static enum file_type file_type_of(const char *full,const struct stat *st) {
    if (S_ISDIR(st->st_mode)) return FILE_DIR;
    if (S_ISLNK(st->st_mode)) return FILE_LINK;
    if (!S_ISREG(st->st_mode)) return FILE_SPECIAL;
    int fd=open(full,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if (fd<0) return FILE_SPECIAL;
    unsigned char data[512];
    ssize_t n=read(fd,data,sizeof(data));
    close(fd);
    return n<0?FILE_SPECIAL:file_header(data,(size_t)n);
}
static inline void file_details(char *out,size_t size,const char *full) {
    static const char *labels[]={
        "File", "Folder", "ZIP archive", "RAR archive", "Debian package",
        "MZ executable", "ELF x86-64 program", "Other ELF or library",
        "Binary data", "Symbolic link", "Special or unreadable item", "Photo", "Linux AppImage (type 2)", "Mach-O (needs macOS)"
    };
    struct stat st;
    if (lstat(full,&st)) { snprintf(out,size,"Cannot inspect: %.64s",strerror(errno)); return; }
    snprintf(out,size,"%s   %lld bytes   mode %03o",labels[file_type_of(full,&st)],
             (long long)st.st_size,(unsigned)(st.st_mode&0777));
}
/* Prepare a single literal argv[0] for the native command parser. The user
 * must still press Enter before any executable starts. */
static inline int file_command(char *out,size_t size,const char *full) {
    if (!full || *full!='/' || size<4) return af_fail(EINVAL);
    size_t n=0;
    out[n++]='"';
    for (const unsigned char *p=(const unsigned char *)full;*p;p++) {
        if (*p<32 || *p==127) return af_fail(EINVAL);
        if (n+4>size) return af_fail(ENAMETOOLONG);
        if (*p=='"' || *p=='\\') out[n++]='\\';
        out[n++]=(char)*p;
    }
    out[n++]='"';out[n]=0;
    return 0;
}
static inline int launch_command(char *out,size_t size,const char *full,enum file_type kind){
    static const char flag[]=" --appimage-extract-and-run";
    if(file_command(out,size,full))return -1;
    if(kind==FILE_APPIMAGE){
        size_t used=strlen(out);
        if(size-used<sizeof(flag))return af_fail(E2BIG);
        memcpy(out+used,flag,sizeof(flag));
    }
    return 0;
}
#endif
