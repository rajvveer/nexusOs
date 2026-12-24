/* The user's Trash as freedesktop.org defines it (~/.local/share/Trash: files/NAME and info/NAME.trashinfo with the
 * original path and the date), so other programs see the same Trash. An item on another file system cannot be renamed
 * into it (EXDEV); Files then keeps it in that folder's own .NexusTrash (aurora_file_ops.h). */
#ifndef AURORA_TRASH_H
#define AURORA_TRASH_H
#include <time.h>
#include "aurora_file_ops.h"
static inline void trash_folder(char *out,size_t size,const char *part) {
    const char *data=getenv("XDG_DATA_HOME"),*home=getenv("HOME");
    if (data && *data=='/') snprintf(out,size,"%s/Trash%s%s",data,*part?"/":"",part);
    else snprintf(out,size,"%s/.local/share/Trash%s%s",home && *home=='/'?home:"/home/nexus",*part?"/":"",part);
}
static inline int trash_make(void) {
    char path[PATH_MAX];
    trash_folder(path,sizeof(path),"files");
    for (char *p=path+1;*p;p++) if (*p=='/') { *p=0; if (mkdir(path,0700) && errno!=EEXIST) return -1; *p='/'; }
    if (mkdir(path,0700) && errno!=EEXIST) return -1;
    trash_folder(path,sizeof(path),"info");
    return mkdir(path,0700) && errno!=EEXIST?-1:0;
}
static inline void trash_info(char *out,size_t size,const char *stored) {
    trash_folder(out,size,"info");
    size_t n=strlen(out);
    snprintf(out+n,size-n,"/%s.trashinfo",stored);
}
static inline int trash_sync(const char *part) {
    char dir[PATH_MAX];
    trash_folder(dir,sizeof(dir),part);
    int fd=open(dir,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if (fd<0) return -1;
    int rc=fsync(fd); close(fd); return rc;
}
/* Moves full there; stored (NAME_MAX+1) gets its name in the Trash. */
static inline int trash_put(const char *full,char *stored) {
    const char *leaf=strrchr(full,'/');
    char files[PATH_MAX],info[PATH_MAX],dest[PATH_MAX];
    trash_folder(files,sizeof(files),"files");
    size_t n=strlen(files);
    if (!leaf || !af_name(leaf+1)) return af_fail(EINVAL);
    if (!strncmp(full,files,n) && (!full[n] || full[n]=='/')) return af_fail(EINVAL);
    if (!strncmp(files,full,strlen(full)) && files[strlen(full)]=='/') return af_fail(EBUSY); /* the folder that holds the Trash */
    if (trash_make()) return -1;
    leaf++;
    for (int i=1;i<10000;i++) {
        if (i==1) snprintf(stored,NAME_MAX+1,"%.240s",leaf); else snprintf(stored,NAME_MAX+1,"%.230s.%d",leaf,i);
        trash_info(info,sizeof(info),stored);
        int fd=open(info,O_CREAT|O_EXCL|O_WRONLY|O_CLOEXEC|O_NOFOLLOW,0600);
        if (fd<0) { if (errno==EEXIST) continue; return -1; }
        char text[PATH_MAX*3+80]="[Trash Info]\nPath=";
        size_t at=strlen(text);
        for (const unsigned char *p=(const unsigned char *)full;*p;p++) {
            if ((*p>='a'&&*p<='z')||(*p>='A'&&*p<='Z')||(*p>='0'&&*p<='9')||strchr("/._-~",*p)) text[at++]=(char)*p;
            else at+=(size_t)sprintf(text+at,"%%%02X",*p);
        }
        time_t now=time(NULL); struct tm tm; localtime_r(&now,&tm);
        at+=strftime(text+at,sizeof(text)-at,"\nDeletionDate=%Y-%m-%dT%H:%M:%S\n",&tm);
        int rc=af_write(fd,text,at);
        if (!rc) rc=fsync(fd);
        int saved=errno; close(fd); errno=saved;
        if (!rc) rc=af_join(dest,files,stored);
        if (!rc) rc=af_move(full,dest);
        if (!rc) { trash_sync("info"); return 0; }
        saved=errno; unlink(info); errno=saved;
        if (saved!=EEXIST) return -1;
    }
    return af_fail(EEXIST);
}
/* The original path (PATH_MAX) and the date of an item; false: no record. */
static inline bool trash_origin(const char *stored,char *path,int64_t *when) {
    char info[PATH_MAX],line[PATH_MAX*3+80];
    trash_info(info,sizeof(info),stored);
    FILE *f=fopen(info,"re");
    if (!f) return false;
    bool found=false;
    while (fgets(line,sizeof(line),f)) {
        line[strcspn(line,"\r\n")]=0;
        if (!strncmp(line,"Path=",5) && line[5]=='/') {
            size_t n=0;
            for (const char *p=line+5;*p && n+1<PATH_MAX;p++) {
                unsigned value;
                if (*p=='%' && sscanf(p+1,"%2x",&value)==1 && value) { path[n++]=(char)value; p+=2; }
                else path[n++]=*p;
            }
            path[n]=0; found=true;
        } else if (!strncmp(line,"DeletionDate=",13) && when) {
            struct tm tm={.tm_isdst=-1};
            if (sscanf(line+13,"%d-%d-%dT%d:%d:%d",&tm.tm_year,&tm.tm_mon,&tm.tm_mday,&tm.tm_hour,&tm.tm_min,&tm.tm_sec)==6) {
                tm.tm_year-=1900; tm.tm_mon--; *when=(int64_t)mktime(&tm);
            }
        }
    }
    fclose(f); return found;
}
static inline void trash_forget(const char *stored) { char info[PATH_MAX]; trash_info(info,sizeof(info),stored); unlink(info); }
/* Back to where it was (dest PATH_MAX: that place). An existing item there is never replaced (EEXIST). */
static inline int trash_restore(const char *stored,char *dest) {
    char files[PATH_MAX],source[PATH_MAX];
    trash_folder(files,sizeof(files),"files");
    if (af_join(source,files,stored)) return -1;
    if (!trash_origin(stored,dest,NULL)) return af_fail(ENOENT);
    if (af_move(source,dest)) return -1;
    trash_forget(stored); return 0;
}
/* Deletes for good. */
static inline int trash_drop(const char *stored) {
    char files[PATH_MAX]; struct stat st;
    trash_folder(files,sizeof(files),"files");
    if (!af_name(stored)) return af_fail(EINVAL);
    int fd=open(files,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if (fd<0) return -1;
    af_discard(fd,stored);
    int left=fstatat(fd,stored,&st,AT_SYMLINK_NOFOLLOW);
    close(fd);
    if (!left) return af_fail(EACCES);
    trash_forget(stored); return 0;
}
#endif
