/* File operations shared by Aurora Files and the disposable guest tests.
 * Never replace an existing name. Keep cuts on the same filesystem and make
 * trash reversible even on a removable disk. */
#ifndef AURORA_FILE_OPS_H
#define AURORA_FILE_OPS_H
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define AF_TRASH ".NexusTrash"
static inline int af_fail(int code) { errno=code; return -1; }
static inline bool af_name(const char *leaf) {
    if (!leaf || !*leaf || !strcmp(leaf,".") || !strcmp(leaf,"..") ||
        strlen(leaf)>NAME_MAX || strchr(leaf,'/') || strchr(leaf,'\\')) return false;
    for (const unsigned char *p=(const unsigned char *)leaf; *p; ++p)
        if (*p<32 || *p==127) return false;
    return true;
}
/* A name out of a folder that may be a stranger's stick: it has to stay inside that folder. */
static inline bool af_entry(const char *leaf) {
    return *leaf && !strchr(leaf,'/') && strcmp(leaf,".") && strcmp(leaf,"..");
}
static inline int af_join(char *dest,const char *dir,const char *leaf) {
    if (!af_name(leaf)) return af_fail(EINVAL);
    int n=snprintf(dest,PATH_MAX,"%s%s%s",dir,!strcmp(dir,"/")?"":"/",leaf);
    return n<0 || n>=PATH_MAX ? af_fail(ENAMETOOLONG) : 0;
}
static inline int af_move(const char *src,const char *dest) {
    return renameat2(AT_FDCWD,src,AT_FDCWD,dest,RENAME_NOREPLACE);
}
static inline int af_trash(const char *dir,const char *leaf,bool restore) {
    char bin[PATH_MAX],live[PATH_MAX],stored[PATH_MAX];
    if (!strcasecmp(leaf,AF_TRASH)) return af_fail(EINVAL);
    if (af_join(bin,dir,AF_TRASH) || af_join(live,dir,leaf) || af_join(stored,bin,leaf)) return -1;
    if (!restore && mkdir(bin,0700) && errno!=EEXIST) return -1;
    struct stat st;
    if (lstat(bin,&st)) return -1;
    if (!S_ISDIR(st.st_mode)) return af_fail(ENOTDIR);
    return restore ? af_move(stored,live) : af_move(live,stored);
}
/* A caller that shows progress shares these counters with the process that copies. */
struct af_progress { volatile uint64_t done,total; volatile int cancel; };
static struct af_progress *af_watch;
static inline int af_write(int fd,const void *buf,size_t size) {
    const char *p=buf;
    while (size) {
        ssize_t n=write(fd,p,size);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) return af_fail(n<0?errno:EIO);
        size-=(size_t)n; p+=n;
    }
    return 0;
}
/* Called only on the private mkdtemp directory of an unsuccessful operation. */
static inline void af_discard(int parent,const char *name) {
    int fd=openat(parent,name,O_DIRECTORY|O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if (fd<0) { unlinkat(parent,name,0); return; }
    DIR *d=fdopendir(fd);
    if (!d) { close(fd); return; }
    struct dirent *e;
    while ((e=readdir(d))) {
        if (af_entry(e->d_name)) af_discard(fd,e->d_name);
    }
    closedir(d);
    unlinkat(parent,name,AT_REMOVEDIR);
}
static int af_copy_node(int parent,const char *src,int target,const char *name,unsigned depth,
                        dev_t staging_dev,ino_t staging_ino) {
    if (depth>48) return af_fail(ELOOP);
    struct stat before;
    if (fstatat(parent,src,&before,AT_SYMLINK_NOFOLLOW)) return -1;
    if (!S_ISREG(before.st_mode) && !S_ISDIR(before.st_mode)) return af_fail(ENOTSUP);
    int in=openat(parent,src,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if (in<0) return -1;
    struct stat st;
    int rc=fstat(in,&st);
    if (!rc && (before.st_dev!=st.st_dev || before.st_ino!=st.st_ino)) rc=af_fail(ESTALE);
    if (!rc && S_ISREG(st.st_mode)) {
        int out=openat(target,name,O_CREAT|O_EXCL|O_WRONLY|O_NOFOLLOW|O_CLOEXEC,0600|(st.st_mode&0100));
        if (out<0) rc=-1;
        else {
            char *buf=malloc(65536);
            if (!buf) rc=af_fail(ENOMEM);
            while (!rc) {
                ssize_t n=read(in,buf,65536);
                if (n<0 && errno==EINTR) continue;
                if (!n) break;
                if (n<0 || af_write(out,buf,(size_t)n)) rc=-1;
                else if (af_watch) {
                    af_watch->done+=(uint64_t)n;
                    if (af_watch->cancel) rc=af_fail(ECANCELED);
                }
            }
            free(buf);
            if (!rc) rc=fsync(out);
            int saved=errno;
            if (close(out) && !rc) rc=-1;
            else errno=saved;
        }
    } else if (!rc && S_ISDIR(st.st_mode)) {
        if (st.st_dev==staging_dev && st.st_ino==staging_ino) rc=af_fail(EINVAL);
        if (!rc) rc=mkdirat(target,name,0700);
        int out=rc?-1:openat(target,name,O_RDONLY|O_NOFOLLOW|O_DIRECTORY|O_CLOEXEC);
        if (out<0) rc=-1;
        DIR *d=rc?NULL:fdopendir(in);
        if (!d) rc=-1;
        else {
            in=-1;
            while (!rc) {
                errno=0;
                struct dirent *e=readdir(d);
                if (!e) { if (errno) rc=-1; break; }
                if (!strcmp(e->d_name,".") || !strcmp(e->d_name,"..") || !strcasecmp(e->d_name,AF_TRASH)) continue;
                rc=af_entry(e->d_name)?af_copy_node(dirfd(d),e->d_name,out,e->d_name,depth+1,staging_dev,staging_ino):af_fail(EIO);
            }
            int saved=errno; closedir(d); errno=saved;
        }
        int saved=errno; if (out>=0) close(out); errno=saved;
    } else if (!rc) rc=af_fail(ENOTSUP);
    int saved=errno; if (in>=0) close(in); errno=saved;
    return rc;
}
static inline int af_copy(const char *src,const char *dir,const char *leaf) {
    char dest[PATH_MAX],temp[PATH_MAX],item[PATH_MAX];
    if (af_join(dest,dir,leaf) || af_join(temp,dir,".nexus-copy-XXXXXX")) return -1;
    struct stat st;
    if (!lstat(dest,&st)) return af_fail(EEXIST);
    if (errno!=ENOENT) return -1;
    size_t n=strlen(src);
    if (!strncmp(dir,src,n) && (!dir[n] || dir[n]=='/')) return af_fail(EINVAL);
    if (!mkdtemp(temp)) return -1;
    int fd=open(temp,O_DIRECTORY|O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    int rc=fd<0?-1:fstat(fd,&st);
    if (!rc) rc=af_join(item,temp,"item");
    if (!rc) rc=af_copy_node(AT_FDCWD,src,fd,"item",0,st.st_dev,st.st_ino);
    if (!rc) rc=af_move(item,dest);
    int saved=errno;
    if (fd>=0) { if (rc) af_discard(fd,"item"); close(fd); }
    rmdir(temp); errno=saved;
    return rc;
}
static inline bool af_text_match(const char *file,const char *term,size_t *budget) {
    struct stat st;
    if (!*budget || lstat(file,&st) || !S_ISREG(st.st_mode)) return false;
    int fd=open(file,O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);
    if (fd<0) return false;
    char buf[8192+NAME_MAX+1];
    size_t keep=0,limit=256*1024,overlap=strlen(term);
    bool hit=false;
    while (limit && *budget && overlap<=NAME_MAX) {
        size_t n=limit<8192?limit:8192;
        if (n>*budget) n=*budget;
        ssize_t got=read(fd,buf+keep,n);
        if (got<0 && errno==EINTR) continue;
        if (got<=0) break;
        *budget-=got; limit-=got; n=keep+got;
        if (memchr(buf,0,n)) break;
        buf[n]=0;
        if (strcasestr(buf,term)) { hit=true; break; }
        keep=overlap<n?overlap:n;
        memmove(buf,buf+n-keep,keep);
    }
    close(fd); return hit;
}
#endif
