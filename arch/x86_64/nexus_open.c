/* /bin/xdg-open: opens a web address in the installed browser, a Windows program with Wine, and every other file or
 * folder with the Aurora application for it (aurora-app open, aurora-app package). */
#define _GNU_SOURCE
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include "local_file.h"

/* Windows programs and installers (a browser download opened from Chrome) run with Wine when it is installed; .exe/.com
 * need the MZ header (a text file named after a domain, such as example.com, is no program). */
static bool windows_file(const char* path){
    static const char* const kinds[]={".exe",".msi",".lnk",".bat",".cmd",".com"};size_t length=strlen(path);
    for(unsigned i=0;i<sizeof(kinds)/sizeof(*kinds);i++){size_t k=strlen(kinds[i]);if(length<=k||strcasecmp(path+length-k,kinds[i]))continue;
        if(i&&i+1<sizeof(kinds)/sizeof(*kinds))return true;
        char magic[2];int fd=open(path,O_RDONLY|O_CLOEXEC|O_NONBLOCK|O_NOCTTY);if(fd<0)return false;
        bool program=read(fd,magic,2)==2&&magic[0]=='M'&&magic[1]=='Z';close(fd);return program;}
    return false;
}
/* URLs (Wine's winebrowser for ShellExecute of links, Chrome for external schemes): http/https open in the installed
 * browser, detached: the first launch file whose program is executable (KEY=VALUE lines, the program, its options and
 * their values; the start page is replaced by the URL, and --no-remote is left out so a running Firefox takes it).
 * Other schemes have no handler here. Status as xdg-open's: 0 opened, 3 no handler, 4 failed. */
static bool url_scheme(const char* text){
    size_t n=0;while((text[n]>='a'&&text[n]<='z')||(text[n]>='A'&&text[n]<='Z')||(n&&((text[n]>='0'&&text[n]<='9')||text[n]=='+'||text[n]=='-'||text[n]=='.')))n++;
    return n>1&&text[n]==':'&&strncasecmp(text,"file:",5);
}
static int open_url(const char* url){
    if(strncasecmp(url,"http://",7)&&strncasecmp(url,"https://",8)){fprintf(stderr,"xdg-open: no application handles %s\n",url);return 3;}
    static const char* const files[]={"/nexus/chrome-desktop-gpu.args","/nexus/chrome-desktop.args","/nexus/apps/firefox.args"};
    for(unsigned i=0;i<sizeof(files)/sizeof(*files);i++){
        if(!i&&access("/dev/dri/renderD128",R_OK|W_OK))continue;
        FILE* file=fopen(files[i],"re");if(!file)continue;
        static char lines[64][4096];char* args[66];int count=0,program=-1;
        for(int n=0;n<64&&fgets(lines[n],sizeof(lines[n]),file);n++){char* line=lines[n];line[strcspn(line,"\r\n")]=0;
            if(!*line||(!count&&!strcmp(line,"--trace")))continue;
            if(program<0&&line[0]!='/'&&!strchr(line,'='))break;
            if(program<0&&line[0]=='/')program=count;
            else if(program>=0&&(url_scheme(line)||!strncasecmp(line,"file:",5)||!strcmp(line,"--no-remote")))continue;
            args[count++]=line;}
        fclose(file);if(program<0||access(args[program],X_OK))continue;
        args[count++]=(char*)url;args[count]=NULL;
        printf("[64] NEXUS OPEN URL browser=%s url=%s\n",args[program],url);fflush(stdout);
        pid_t pid=fork();if(pid<0){perror("xdg-open");return 4;}
        if(!pid){setsid();for(int k=0;k<program;k++)putenv(args[k]);execv(args[program],args+program);perror("xdg-open: start browser");_exit(127);}
        return 0;
    }
    fprintf(stderr,"xdg-open: no web browser is installed for %s\n",url);return 3;
}
int main(int argc,char** argv){
    if(argc!=2){fprintf(stderr,"Usage: xdg-open FILE | FOLDER | http(s)://URL\n");return 2;}
    if(url_scheme(argv[1]))return open_url(argv[1]);
    static char path[PATH_MAX],cwd[PATH_MAX];
    if(!getcwd(cwd,sizeof(cwd))||!local_file(argv[1],cwd,path,sizeof(path))){fprintf(stderr,"xdg-open: only files on this computer and local file:// URLs are accepted: %s\n",argv[1]);return 2;}
    if(access(path,F_OK)){perror(path);return 2;}
    if(!access("/usr/bin/wine",X_OK)&&windows_file(path)){printf("[64] NEXUS OPEN WINDOWS path=%s\n",path);fflush(stdout);
        execl("/usr/bin/wine","wine","start","/unix",path,(char*)NULL);perror("Start Windows program with Wine");return 127;}
    size_t n=strlen(path);bool package=n>4&&!strcasecmp(path+n-4,".deb");
    printf("[64] NEXUS OPEN %s path=%s\n",package?"PACKAGE":"FILE",path);fflush(stdout);
    execl("/bin/aurora-app","aurora-app",package?"package":"open",path,(char*)NULL);perror("xdg-open: /bin/aurora-app");return 4;
}
