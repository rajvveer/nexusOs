/* Small HTTPS WebDAV client for Aurora. Never follow redirects, replace a
 * local destination, or include secrets in the process arguments. */
#ifndef AURORA_CLOUD_H
#define AURORA_CLOUD_H
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

struct cloud_output { int fd; size_t remaining; };
static size_t cloud_write(char *data,size_t width,size_t count,void *opaque) {
    struct cloud_output *out=opaque;
    if (!width || count>out->remaining/width) return 0;
    size_t length=width*count;
    if (out->fd>=0) {
        for (size_t done=0;done<length;) {
            ssize_t n=write(out->fd,data+done,length-done);
            if (n<0 && errno==EINTR) continue;
            if (n<=0) return 0;
            done+=n;
        }
    }
    out->remaining-=length;
    return length;
}
static int cloud_url(char *url,size_t capacity,const char *base,const char *name) {
    if (!base || strncmp(base,"https://",8) || !base[8] || base[8]=='/' ||
        strpbrk(base,"?#@\\") || !name || !*name || strchr(name,'/') || strchr(name,'\\') ||
        !strcmp(name,".") || !strcmp(name,"..") || strlen(name)>NAME_MAX) return -1;
    for (const unsigned char *p=(const unsigned char *)base;*p;p++) if (*p<=32 || *p>=127) return -1;
    size_t n=strlen(base);
    if (n+3*strlen(name)+2>capacity) return -1;
    memcpy(url,base,n);
    if (url[n-1]!='/') url[n++]='/';
    for (const unsigned char *p=(const unsigned char *)name;*p;p++) {
        unsigned c=*p;
        if (c<32 || c==127) return -1;
        if ((c>='a'&&c<='z') || (c>='A'&&c<='Z') || (c>='0'&&c<='9') || strchr("-._~",c))
            url[n++]=(char)c;
        else { snprintf(url+n,4,"%%%02X",c); n+=3; }
    }
    url[n]=0;
    return 0;
}

/* libcurl's stable easy ABI. Load the guest runtime only for a cloud command. */
enum cloud_option {
    DAV_URL=10002, DAV_UPLOAD=46, DAV_INFILESIZE_LARGE=30115, DAV_READ=10009,
    DAV_WRITEFUNCTION=20011, DAV_WRITEDATA=10001, DAV_HTTPHEADER=10023,
    DAV_USERNAME=10173, DAV_PASSWORD=10174, DAV_CAINFO=10065, DAV_PROXY=10004,
    DAV_CONNECTTIMEOUT=78, DAV_TIMEOUT=13, DAV_NOSIGNAL=99, DAV_PROTOCOLS_STR=10318,
    DAV_RESPONSE_CODE=0x200002
};
static int cloud_transfer(int push,const char *base,const char *name,const char *local,
                          const char *user,const char *password,const char *ca) {
    char url[4096],tmp[PATH_MAX]="";
    if (cloud_url(url,sizeof(url),base,name) || !local || !*local || (user && !password)) {
        fputs("Expected an HTTPS folder URL and one remote filename.\n",stderr); return 2;
    }
    void *lib=dlopen("libcurl-gnutls.so.4",RTLD_NOW|RTLD_LOCAL);
    if (!lib) lib=dlopen("libcurl.so.4",RTLD_NOW|RTLD_LOCAL);
    if (!lib) {fputs("Install the desktop libcurl runtime.\n",stderr);return 1;}
    int result=1,created=0;
    FILE *input=NULL;
    struct cloud_output out={-1,push?65536u:512u*1024*1024};
    void *headers=NULL,*easy=NULL;
    void *(*init)(void)=dlsym(lib,"curl_easy_init");
    int (*set)(void*,int,...)=dlsym(lib,"curl_easy_setopt");
    int (*perform)(void*)=dlsym(lib,"curl_easy_perform");
    int (*info)(void*,int,...)=dlsym(lib,"curl_easy_getinfo");
    void (*cleanup)(void*)=dlsym(lib,"curl_easy_cleanup");
    void *(*append)(void*,const char*)=dlsym(lib,"curl_slist_append");
    void (*release)(void*)=dlsym(lib,"curl_slist_free_all");
    const char *(*explain)(int)=dlsym(lib,"curl_easy_strerror");
    if (!init || !set || !perform || !info || !cleanup || !append || !release || !explain || !(easy=init())) {
        fputs("Cannot load WebDAV transport.\n",stderr);goto done;
    }
#define DAV_SET(key,value) do { if(set(easy,DAV_##key,value)) {fputs("Cannot configure " #key "\n",stderr);goto done;} } while(0)
    DAV_SET(URL,url);
    DAV_SET(PROTOCOLS_STR,"https");
    DAV_SET(PROXY,"");
    DAV_SET(CONNECTTIMEOUT,15L);
    DAV_SET(TIMEOUT,180L);
    DAV_SET(NOSIGNAL,1L);
    DAV_SET(WRITEDATA,&out);
    DAV_SET(WRITEFUNCTION,cloud_write);
    if (ca && *ca) DAV_SET(CAINFO,ca);
    if (user) {DAV_SET(USERNAME,user);DAV_SET(PASSWORD,password);}
    struct stat st;
    if (push) {
        if (lstat(local,&st) || !S_ISREG(st.st_mode)) {fputs("Choose a regular file.\n",stderr);goto done;}
        int fd=open(local,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
        if (fd<0 || fstat(fd,&st) || !S_ISREG(st.st_mode) || !(input=fdopen(fd,"rb"))) {
            if(fd>=0)close(fd);
            fputs("Cannot open upload.\n",stderr);goto done;
        }
        headers=append(NULL,"If-None-Match: *");
        if (!headers) goto done;
        DAV_SET(HTTPHEADER,headers);
        DAV_SET(UPLOAD,1L);
        DAV_SET(READ,input);
        DAV_SET(INFILESIZE_LARGE,(long long)st.st_size);
    } else {
        if (!lstat(local,&st) || errno!=ENOENT) {fputs("Destination exists or cannot be checked.\n",stderr);goto done;}
        if (snprintf(tmp,sizeof(tmp),"%s.dav-XXXXXX",local)>=(int)sizeof(tmp)) goto done;
        out.fd=mkstemp(tmp);
        if(out.fd<0){perror("Create download");goto done;}
        created=1;
    }
    int rc=perform(easy);
    if (rc) {fprintf(stderr,"WebDAV transport: %s\n",explain(rc));goto done;}
    long code=0;
    if (info(easy,DAV_RESPONSE_CODE,&code) || (push?(code!=201 && code!=204 && code!=200):code!=200)) {
        fprintf(stderr,"WebDAV HTTP %ld\n",code);goto done;
    }
    if (!push) {
        if (fsync(out.fd)) {perror("Save download");goto done;}
        rc=close(out.fd);out.fd=-1;
        if (rc || renameat2(AT_FDCWD,tmp,AT_FDCWD,local,RENAME_NOREPLACE)) {perror("Publish download");goto done;}
        created=0;
    }
    result=0;
    printf("WebDAV %s complete (HTTP %ld)\n",push?"upload":"download",code);
done:
    if(easy)cleanup(easy);
    if(headers)release(headers);
    if(input)fclose(input);
    if(out.fd>=0)close(out.fd);
    if(created)unlink(tmp);
    dlclose(lib);
    return result;
#undef DAV_SET
}

/* Only accept named accounts. In particular, never interpret input as an
 * inline backend definition, additional flags or a second remote. */
static int cloud_remote(const char *spec) {
    const char *colon=strchr(spec,':');
    if (!colon || colon==spec || *spec=='-' || colon[1]=='/' ||
        strpbrk(colon+1,":\\")) return 0;
    for (const char *p=spec;p<colon;p++)
        if (!((*p>='A' && *p<='Z') || (*p>='a' && *p<='z') ||
              (*p>='0' && *p<='9') || *p=='_' || *p=='-')) return 0;
    for (const char *p=colon+1;*p;) {
        size_t n=strcspn(p,"/");
        if (!n || (n==1 && *p=='.') || (n==2 && !strncmp(p,"..",2))) return 0;
        for (size_t i=0;i<n;i++) if ((unsigned char)p[i]<32 || p[i]==127) return 0;
        p+=n;
        if (*p) p++;
    }
    return 1;
}

static int cloud_help(int status) {
    fputs("cloud config                  Connect Google Drive (drive), OneDrive (onedrive),\n"
          "                              Dropbox (dropbox) or another rclone provider\n"
          "cloud accounts                List configured account names\n"
          "cloud ls ACCOUNT:folder       Browse files and subfolders\n"
          "cloud upload|download LOCAL_DIR ACCOUNT:folder [--dry-run]\n"
          "                              Copy missing files recursively, skip existing names\n"
          "                              Files named rclone.conf* are excluded\n"
          "cloud photos NEW_DIR ACCOUNT:folder [--dry-run]\n"
          "                              Import photos from a phone or PC\n"
          "cloud send-note|receive-note LOCAL.txt ACCOUNT:folder/NAME.txt\n"
          "                              Exchange a text file up to 64 KiB\n"
          "cloud sync start LOCAL_DIR ACCOUNT:folder [SECONDS] [--login]\n"
          "                              Two-way scheduled copies with version history\n"
          "cloud sync start|status|stop  Reuse the saved job, inspect it or disable it\n"
          "cloud check LOCAL_DIR ACCOUNT:folder\n"
          "                              Compare contents in both locations by reading files\n"
          "cloud push|pull LOCAL_FILE REMOTE_NAME\n"
          "                              Single file via HTTPS WebDAV using NEXUS_DAV_URL\n"
          "                              Optional NEXUS_DAV_USER and NEXUS_DAV_CA\n",
          status ? stderr : stdout);
    return status;
}

/* A handoff is always an explicit file. Never send terminal input or
 * print remote text to the terminal. Reject binary and escape sequences. */
static int cloud_text(int fd) {
    struct stat st;
    if (fd<0 || fstat(fd,&st) || !S_ISREG(st.st_mode) ||
        st.st_size<=0 || st.st_size>65536 || lseek(fd,0,SEEK_SET)<0) return 0;
    unsigned char buf[4096];
    for (off_t pos=0;pos<st.st_size;) {
        ssize_t n=read(fd,buf,sizeof(buf));
        if (n<0 && errno==EINTR) continue;
        if (n<=0) return 0;
        for (ssize_t i=0;i<n;i++)
            if ((buf[i]<32 && buf[i]!='\n' && buf[i]!='\r' && buf[i]!='\t') || buf[i]==127) return 0;
        pos+=n;
    }
    return 1;
}

static int cloud_note(int send_note,const char *local,const char *spec) {
    const char *name=strrchr(spec,'/');
    name=name ? name+1 : strchr(spec,':')+1;
    size_t n=strlen(name),m=strlen(local);
    if (n<5 || n>NAME_MAX || *name=='.' || strcmp(name+n-4,".txt") ||
        strspn(name,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")!=n ||
        m<5 || strcmp(local+m-4,".txt") || m>=PATH_MAX || strlen(spec)>=PATH_MAX) {
        fputs("Use .txt files and a simple remote filename such as meeting-1.txt.\n",stderr);
        return 2;
    }
    const char *exe="/usr/bin/rclone";
    if (send_note) {
        int fd=open(local,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
        int valid=cloud_text(fd);
        if (fd>=0) close(fd);
        if (!valid) {
            fputs("Choose a nonempty plain text file up to 64 KiB.\n",stderr);
            return 2;
        }
        execl(exe,"rclone","copyto","--immutable","--checksum","--no-update-modtime",
              "--max-transfer=65537","--cutoff-mode=HARD","--retries=1",
              "--copy-links=false","--links=false","--",local,spec,(char *)NULL);
        perror("Start note transfer");
        return 127;
    }
    /* Match a literal filename in its parent, so a directory named *.txt
     * cannot cause a recursive download or a concatenation of its children. */
    char parent[PATH_MAX],filter[NAME_MAX+12],tmp[PATH_MAX];
    struct stat st;
    if (!lstat(local,&st) || errno!=ENOENT ||
        snprintf(tmp,sizeof(tmp),"%s.note-XXXXXX",local)>=(int)sizeof(tmp)) {
        fputs("Choose a new local filename for the incoming note.\n",stderr);
        return 2;
    }
    memcpy(parent,spec,name-spec);
    parent[name-spec]=0;
    snprintf(filter,sizeof(filter),"--include=/%s",name);
    int fd=mkstemp(tmp);
    if (fd<0) {perror("Create note");return 1;}
    pid_t child=fork();
    if (!child) {
        if (dup2(fd,STDOUT_FILENO)<0) _exit(1);
        if (fd!=STDOUT_FILENO) close(fd);
        execl(exe,"rclone","cat","--max-depth=1","--count=65537","--retries=1",
              "--copy-links=false","--links=false",filter,"--",parent,(char *)NULL);
        _exit(127);
    }
    int status=0;
    pid_t waited=-1;
    if (child>0) do { waited=waitpid(child,&status,0); } while (waited<0 && errno==EINTR);
    int ok=waited>0 && WIFEXITED(status) && !WEXITSTATUS(status) && cloud_text(fd) && !fsync(fd);
    if (close(fd)) ok=0;
    if (ok && !renameat2(AT_FDCWD,tmp,AT_FDCWD,local,RENAME_NOREPLACE)) return 0;
    unlink(tmp);
    fputs("Cannot receive note. Check the path, format and 64 KiB limit.\n",stderr);
    return 1;
}

static int cloud_folder(int argc,char **argv) {
    const char *exe="/usr/bin/rclone",*cmd=argv[0];
    const char *exclude_config="--exclude=rclone.conf*";
    umask(0077);
    if (argc==3 && (!strcmp(cmd,"send-note") || !strcmp(cmd,"receive-note")) &&
        !strchr(argv[1],':') && cloud_remote(argv[2]))
        return cloud_note(!strcmp(cmd,"send-note"),argv[1],argv[2]);
    if (!strcmp(cmd,"photos") && (argc==3 || (argc==4 && !strcmp(argv[3],"--dry-run"))) &&
        *argv[1] && !strchr(argv[1],':') && cloud_remote(argv[2]) && strchr(argv[2],':')[1]) {
        struct stat st;
        if (!lstat(argv[1],&st) || errno!=ENOENT || (argc==3 && mkdir(argv[1],0700))) {
            fputs("Choose a new photo directory inside an existing directory.\n",stderr);
            return 2;
        }
        execl(exe,"rclone","copy","--ignore-existing","--ignore-case",
              "--include=*.{jpg,jpeg,png,heic,heif,webp,avif,dng}","--max-size=50M",
              "--max-transfer=512M","--cutoff-mode=HARD","--retries=1","--transfers=1",
              "--copy-links=false","--links=false",argc==4?"--dry-run":"--verbose",
              "--",argv[2],argv[1],(char *)NULL);
    } else if (argc==1 && !strcmp(cmd,"config")) {
        if (!isatty(STDIN_FILENO)) {
            fputs("Run /bin/aurora-app cloud config in Open Shell for interactive setup.\n",stderr);
            return 2;
        }
        fputs("Choose n to add an account. Use a name like work or photos.\n"
              "Storage types: drive (Google Drive), onedrive, dropbox, sftp (phone or PC).\n",stderr);
        execl(exe,"rclone","config",(char *)NULL);
    } else if (argc==1 && !strcmp(cmd,"accounts")) {
        execl(exe,"rclone","listremotes",(char *)NULL);
    } else if (argc==2 && !strcmp(cmd,"ls") && cloud_remote(argv[1])) {
        execl(exe,"rclone","lsf","--",argv[1],(char *)NULL);
    } else {
        int up=!strcmp(cmd,"upload"),down=!strcmp(cmd,"download"),check=!strcmp(cmd,"check");
        if ((!up && !down && !check) ||
            (argc!=3 && !(argc==4 && !check && !strcmp(argv[3],"--dry-run"))) ||
            !*argv[1] || strchr(argv[1],':') || !cloud_remote(argv[2])) return cloud_help(2);
        struct stat st;
        if (lstat(argv[1],&st) ? (!down || errno!=ENOENT) : !S_ISDIR(st.st_mode)) {
            fputs("Choose a local directory. A download may also use a new directory.\n",stderr);
            return 2;
        }
        if (check) {
            execl(exe,"rclone","check","--download","--checkers=2",exclude_config,"--",argv[1],argv[2],(char *)NULL);
        } else {
            execl(exe,"rclone","copy","--ignore-existing","--create-empty-src-dirs",
                  "--no-update-dir-modtime","--transfers=2","--checkers=2",
                  "--copy-links=false","--links=false",exclude_config,
                  argc==4?"--dry-run":"--verbose","--",up?argv[1]:argv[2],
                  up?argv[2]:argv[1],(char *)NULL);
        }
    }
    perror("Cannot start /usr/bin/rclone");
    return 127;
}

#include "aurora_cloud_sync.h"

static inline int cloud_main(int argc,char **argv) {
    if (!argc || !strcmp(argv[0],"help")) return cloud_help(0);
    if (!strcmp(argv[0],"sync")) return cloud_sync_command(argc-1,argv+1);
    if (strcmp(argv[0],"push") && strcmp(argv[0],"pull")) return cloud_folder(argc,argv);
    if (argc!=3) return cloud_help(2);
    const char *user=getenv("NEXUS_DAV_USER");
    char *password=NULL;
    if(user && *user) {
        if (!isatty(0)) {fputs("Use Open Shell for a private password prompt.\n",stderr);return 2;}
        password=getpass("WebDAV app password: ");
        if (!password || !*password) return 2;
    } else user=NULL;
    int rc=cloud_transfer(!strcmp(argv[0],"push"),getenv("NEXUS_DAV_URL"),argv[2],argv[1],user,password,getenv("NEXUS_DAV_CA"));
    if(password)explicit_bzero(password,strlen(password));
    return rc;
}
#endif
