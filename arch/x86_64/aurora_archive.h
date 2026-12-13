/* Aurora Files archive worker. Extract into a private tree, then publish once.
 * Only plain files and directories are created. Never restore modes or links. */
#ifndef AURORA_ARCHIVE_H
#define AURORA_ARCHIVE_H
#include "aurora_file_ops.h"
#include <dlfcn.h>
#include <stdint.h>

#define AF_AR_LIMIT (512u<<20)
#define AF_AR_COUNT 4096
#define AF_AR_BUFFER 32768

/* Return an open file or directory. Only traverse directory descriptors
 * below the staging root, even when an archive mixes files and folders. */
static int af_member(int root,const char *name,bool directory) {
    char path[PATH_MAX];
    if (!name || !*name || strlen(name)>=sizeof(path) || strchr(name,':')) return af_fail(EINVAL);
    strcpy(path,name);
    if (directory && path[strlen(path)-1]=='/') path[strlen(path)-1]=0;
    int fd=dup(root);
    if (fd<0) return -1;
    char *part=path;
    for (unsigned depth=0;;depth++) {
        char *slash=strchr(part,'/');
        if (slash) *slash=0;
        int next;
        if (depth>=32 || !af_name(part) || !strcasecmp(part,AF_TRASH)) {
            next=af_fail(EINVAL);
        } else if (slash || directory) {
            if (mkdirat(fd,part,0700) && errno!=EEXIST) next=-1;
            else next=openat(fd,part,O_DIRECTORY|O_NOFOLLOW|O_RDONLY|O_CLOEXEC);
        } else next=openat(fd,part,O_CREAT|O_EXCL|O_NOFOLLOW|O_WRONLY|O_CLOEXEC,0600);
        int saved=errno; close(fd); errno=saved;
        if (next<0 || !slash) return next;
        fd=next; part=slash+1;
    }
}

static int af_member_close(int fd,int rc,bool directory) {
    if (!rc && !directory) rc=fsync(fd);
    int saved=errno;
    if (close(fd) && !rc) return -1;
    errno=saved;
    return rc;
}

static int af_read_at(int fd,void *data,size_t len,off_t pos) {
    unsigned char *p=data;
    while (len) {
        ssize_t n=pread(fd,p,len,pos);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) return af_fail(n<0?errno:EINVAL);
        len-=n; p+=n; pos+=n;
    }
    return 0;
}
static unsigned af_u16(const uint8_t *p) { return p[0]|(p[1]<<8); }
static uint32_t af_u32(const uint8_t *p) { return af_u16(p)|((uint32_t)af_u16(p+2)<<16); }

/* Stable zlib 1.x stream ABI. The desktop SDK includes the shared library
 * through the browser runtime, without the development headers. */
struct af_zstream {
    const uint8_t *next_in;
    unsigned avail_in;
    unsigned long total_in;
    uint8_t *next_out;
    unsigned avail_out;
    unsigned long total_out;
    char *msg;
    void *state;
    void *(*zalloc)(void *,unsigned,unsigned);
    void (*zfree)(void *,void *);
    void *opaque;
    int data_type;
    unsigned long adler,reserved;
};
struct af_zlib {
    int (*init)(struct af_zstream *,int,const char *,int);
    int (*inflate)(struct af_zstream *,int);
    int (*end)(struct af_zstream *);
    unsigned long (*crc)(unsigned long,const uint8_t *,unsigned);
};

static int af_unzip_data(const struct af_zlib *z,int in,int out,off_t start,unsigned packed,
                         unsigned size,unsigned expected,bool deflate) {
    struct af_zstream stream={0};
    if (deflate && z->init(&stream,-15,"1",sizeof(stream))) return af_fail(EIO);
    uint8_t input[AF_AR_BUFFER],output[AF_AR_BUFFER];
    unsigned remaining=size,crc=0;
    int rc=0;
    for (;;) {
        if (!stream.avail_in && packed) {
            unsigned n=packed>sizeof(input)?sizeof(input):packed;
            if (af_read_at(in,input,n,start)) { rc=-1; break; }
            stream.next_in=input; stream.avail_in=n; start+=n; packed-=n;
        }
        const uint8_t *bytes=input;
        unsigned amount=stream.avail_in;
        bool ended=!packed;
        if (deflate) {
            stream.next_out=output; stream.avail_out=sizeof(output);
            int result=z->inflate(&stream,0);
            if (result!=0 && result!=1) { rc=af_fail(EINVAL); break; }
            ended=result==1;
            bytes=output; amount=sizeof(output)-stream.avail_out;
        } else stream.avail_in=0;
        if (amount>remaining) { rc=af_fail(EFBIG); break; }
        if (amount && af_write(out,bytes,amount)) { rc=-1; break; }
        remaining-=amount;
        crc=z->crc(crc,bytes,amount);
        if (ended) {
            if (remaining || packed || stream.avail_in || crc!=expected) rc=af_fail(EBADMSG);
            break;
        }
    }
    if (deflate) z->end(&stream);
    return rc;
}

/* Central directory sizes also handle non-seekable ZIP producers that put
 * a data descriptor after the file. Limit all reads to this one archive. */
static int af_unzip(const struct af_zlib *z,int in,int root,off_t length) {
    uint8_t tail[65535+22];
    if (length<22) return af_fail(EINVAL);
    int bytes=length>(off_t)sizeof(tail)?(int)sizeof(tail):(int)length;
    if (af_read_at(in,tail,bytes,length-bytes)) return -1;
    int i=bytes-22;
    while (i>=0 && (af_u32(tail+i)!=0x06054b50 || i+22+(int)af_u16(tail+i+20)!=bytes)) --i;
    if (i<0) return af_fail(EINVAL);
    const uint8_t *end=tail+i;
    unsigned count=af_u16(end+10);
    if (af_u32(end+4) || af_u16(end+8)!=count || count==65535) return af_fail(ENOTSUP);
    if (count>AF_AR_COUNT) return af_fail(EFBIG);
    off_t central=af_u32(end+16),pos=central,limit=length-bytes+i;
    if (central+af_u32(end+12)!=limit) return af_fail(EINVAL);
    unsigned budget=AF_AR_LIMIT;
    for (unsigned j=0;j<count;j++) {
        uint8_t h[46],local[30];
        char name[PATH_MAX],original[PATH_MAX];
        if (pos+46>limit || af_read_at(in,h,sizeof(h),pos) || af_u32(h)!=0x02014b50) return af_fail(EINVAL);
        unsigned flags=af_u16(h+8),method=af_u16(h+10),crc=af_u32(h+16);
        unsigned packed=af_u32(h+20),size=af_u32(h+24),n=af_u16(h+28);
        off_t offset=af_u32(h+42);
        if (af_u16(h+34) || flags&~0x80eu || (method!=0 && method!=8)) return af_fail(ENOTSUP);
        if (size>budget) return af_fail(EFBIG);
        budget-=size;
        if (!n || n>=sizeof(name) || pos+46+n>limit || offset+30+n>central) return af_fail(EINVAL);
        if (af_read_at(in,name,n,pos+46) || af_read_at(in,local,sizeof(local),offset) ||
            af_read_at(in,original,n,offset+30)) return -1;
        pos+=46+n+af_u16(h+30)+af_u16(h+32);
        name[n]=0;
        bool directory=name[n-1]=='/';
        unsigned type=af_u16(h+40)&S_IFMT;
        if (type && type!=(directory?S_IFDIR:S_IFREG)) return af_fail(ENOTSUP);
        off_t start=offset+30+n+af_u16(local+28);
        if (pos>limit || start+packed>central || memchr(name,0,n) || memcmp(name,original,n) ||
            af_u32(local)!=0x04034b50 || af_u16(local+6)!=flags || af_u16(local+8)!=method ||
            af_u16(local+26)!=n || (!method && size!=packed) || (directory && size)) return af_fail(EINVAL);
        if (!(flags&8) && (af_u32(local+14)!=crc || af_u32(local+18)!=packed || af_u32(local+22)!=size))
            return af_fail(EINVAL);
        int fd=af_member(root,name,directory);
        if (fd<0) return -1;
        int rc=af_unzip_data(z,in,fd,start,packed,size,crc,method==8);
        if (af_member_close(fd,rc,directory)) return -1;
    }
    return pos==limit?0:af_fail(EINVAL);
}

static int af_zip_reader(int in,int root,off_t size) {
    void *lib=dlopen("libz.so.1",RTLD_NOW|RTLD_LOCAL);
    if (!lib) return af_fail(ENOTSUP);
    struct af_zlib z={dlsym(lib,"inflateInit2_"),dlsym(lib,"inflate"),
                      dlsym(lib,"inflateEnd"),dlsym(lib,"crc32")};
    int rc=z.init && z.inflate && z.end && z.crc ? af_unzip(&z,in,root,size) : af_fail(ENOTSUP);
    int saved=errno; dlclose(lib); errno=saved;
    return rc;
}

/* libarchive may skip the payload CRC on stored classic RAR files. Walk
 * the classic headers alongside it to verify every decoded regular file.
 * Reject split, encrypted and large records outside the single-volume limit. */
typedef unsigned long (*af_rar_crc)(unsigned long,const uint8_t *,unsigned);
static int af_rar4_next(int in,off_t *cursor,off_t length,af_rar_crc crc,
                        int64_t size,uint32_t *expected) {
    uint8_t header[65535];
    while (*cursor<length) {
        if (length-*cursor<7 || af_read_at(in,header,7,*cursor)) return af_fail(EBADMSG);
        unsigned type=header[2],flags=af_u16(header+3),n=af_u16(header+5);
        if (n<7 || n>length-*cursor || af_read_at(in,header+7,n-7,*cursor+7) ||
            (crc(0,header+2,n-2)&0xffff)!=af_u16(header)) return af_fail(EBADMSG);
        if ((flags&0x8000) && n<11) return af_fail(EBADMSG);
        unsigned packed=(flags&0x8000)?af_u32(header+7):0;
        *cursor+=n+(off_t)packed;
        if (*cursor>length) return af_fail(EBADMSG);
        if (type==0x73 && flags&0x81) return af_fail(ENOTSUP);
        if (type!=0x74) continue;
        if (!(flags&0x8000) || (flags&0x107)) return af_fail(ENOTSUP);
        if (n<32 || af_u32(header+11)!=size) return af_fail(EBADMSG);
        *expected=af_u32(header+16);
        return 0;
    }
    return af_fail(EBADMSG);
}

/* RAR support is optional on a minimal installation. Use only the RAR
 * readers, with the same constrained output path as the ZIP decoder. */
static int af_rar_reader(int in,int root,off_t length,bool classic) {
    void *lib=dlopen("libarchive.so.13",RTLD_NOW|RTLD_LOCAL);
    if (!lib) return af_fail(ENOTSUP);
    void *(*create)(void)=dlsym(lib,"archive_read_new");
    int (*rar)(void *)=dlsym(lib,"archive_read_support_format_rar");
    int (*rar5)(void *)=dlsym(lib,"archive_read_support_format_rar5");
    int (*begin)(void *,int,size_t)=dlsym(lib,"archive_read_open_fd");
    int (*header)(void *,void **)=dlsym(lib,"archive_read_next_header");
    const char *(*name)(void *)=dlsym(lib,"archive_entry_pathname");
    const char *(*linkname)(void *)=dlsym(lib,"archive_entry_hardlink");
    int (*encrypted)(void *)=dlsym(lib,"archive_entry_is_encrypted");
    unsigned (*kind)(void *)=dlsym(lib,"archive_entry_filetype");
    int64_t (*size)(void *)=dlsym(lib,"archive_entry_size");
    ssize_t (*data)(void *,void *,size_t)=dlsym(lib,"archive_read_data");
    int (*finish)(void *)=dlsym(lib,"archive_read_free");
    af_rar_crc crc=dlsym(lib,"crc32");
    off_t cursor=7;
    void *a=NULL;
    int rc=-1;
    errno=ENOTSUP;
    if (!create || !rar || !begin || !header || !name || !linkname || !encrypted || !kind || !size || !data || !finish ||
        (classic && !crc))
        goto done;
    a=create();
    if (!a || rar(a) || (rar5 && rar5(a)) || begin(a,in,AF_AR_BUFFER)) { errno=ENOTSUP; goto done; }
    unsigned budget=AF_AR_LIMIT;
    for (unsigned count=0;;count++) {
        void *entry=NULL;
        int status=header(a,&entry);
        /* Some truncated RAR headers look like EOF before the first member. */
        if (status==1 && count) { rc=0; break; }
        if (status || !entry) { errno=EBADMSG; break; }
        unsigned mode=kind(entry);
        bool directory=mode==S_IFDIR;
        int64_t left=size(entry);
        if (encrypted(entry) || linkname(entry) || (!directory && mode!=S_IFREG) || (directory && left)) {
            errno=ENOTSUP; break;
        }
        if (count>=AF_AR_COUNT || left<0 || left>budget) { errno=EFBIG; break; }
        uint32_t actual=0,expected=0;
        if (classic && af_rar4_next(in,&cursor,length,crc,left,&expected)) break;
        budget-=left;
        int fd=af_member(root,name(entry),directory);
        if (fd<0) break;
        int result=0;
        for (;;) {
            uint8_t buf[AF_AR_BUFFER];
            ssize_t n=data(a,buf,sizeof(buf));
            if (n<0 || n>left || (!n && left)) { result=af_fail(EBADMSG); break; }
            if (!n) break;
            if (af_write(fd,buf,n)) { result=-1; break; }
            if (classic) actual=crc(actual,buf,n);
            left-=n;
        }
        if (!result && classic && !directory && actual!=expected) result=af_fail(EBADMSG);
        if (af_member_close(fd,result,directory)) break;
    }
done:;
    int saved=errno;
    if (a && finish(a) && !rc) { rc=-1; saved=EIO; }
    dlclose(lib); errno=saved;
    return rc;
}

static inline int af_extract(const char *full,const char *dir,const char *leaf) {
    char dest[PATH_MAX],temp[PATH_MAX];
    if (af_join(dest,dir,leaf) || af_join(temp,dir,".nexus-extract-XXXXXX")) return -1;
    if (!strcasecmp(leaf,AF_TRASH)) return af_fail(EINVAL);
    struct stat st;
    if (!lstat(dest,&st)) return af_fail(EEXIST);
    if (errno!=ENOENT) return -1;
    if (lstat(full,&st)) return -1;
    if (!S_ISREG(st.st_mode)) return af_fail(EINVAL);
    int in=open(full,O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);
    if (in<0) return -1;
    int rc=fstat(in,&st);
    if (!rc && !S_ISREG(st.st_mode)) rc=af_fail(EINVAL);
    if (!rc && st.st_size>AF_AR_LIMIT) rc=af_fail(EFBIG);
    uint8_t hdr[7];
    if (!rc) rc=af_read_at(in,hdr,sizeof(hdr),0);
    if (!rc && !mkdtemp(temp)) rc=-1;
    if (!rc) {
        int root=open(temp,O_DIRECTORY|O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
        if (root<0) rc=-1;
        else if (!memcmp(hdr,"PK",2)) rc=af_zip_reader(in,root,st.st_size);
        else if (!memcmp(hdr,"Rar!\x1a\x07",6) && hdr[6]<=1) rc=af_rar_reader(in,root,st.st_size,hdr[6]==0);
        else rc=af_fail(ENOTSUP);
        if (!rc) rc=af_move(temp,dest);
        int saved=errno;
        if (root>=0) close(root);
        if (rc) af_discard(AT_FDCWD,temp);
        errno=saved;
    }
    int saved=errno; close(in); errno=saved;
    return rc;
}
#endif
