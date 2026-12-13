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

static inline int cloud_main(int argc,char **argv) {
    if (argc!=3 || (strcmp(argv[0],"push") && strcmp(argv[0],"pull"))) {
        fputs("Usage: cloud push|pull LOCAL_FILE REMOTE_NAME\nSet NEXUS_DAV_URL and optionally NEXUS_DAV_USER, NEXUS_DAV_CA.\n",stderr);
        return 2;
    }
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
