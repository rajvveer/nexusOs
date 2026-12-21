/* Native filesystem and process backends for the Aurora desktop tools. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "aurora_extra.h"
#include "aurora_places.h"
#include "aurora_steam.h"   /* steam.exe opened in Files starts as from Launchpad */
#include "../../kernel/window.h"
#include "../../kernel/appui.h"
#include "../../kernel/macui.h"

enum tool {NONE,NOTES,FILES,TERMINAL,HELP,MONITOR,PHOTOS,HOME};
static enum tool tool;
static char message[256],path[PATH_MAX];
static int scroll,view_rows=1,view_cols=1;
static bool dirty,load_failed,discard;
static char *text;
static size_t length,capacity,cursor;
static struct stat loaded;
static bool existed;
static char **entries;
static size_t entry_count,selected;
static size_t last_clicked=SIZE_MAX;
static uint64_t last_click_time;
static pid_t worker=-1;
static int worker_input=-1,worker_output=-1;
static char output[65536],command[4096];
static size_t output_len,command_len;
extern void aurora_child_disconnect(void);

static void error(const char *operation){snprintf(message,sizeof(message),"%s: %s",operation,strerror(errno));}
static bool reserve(size_t size){
    if(size<=capacity)return true;if(size>SIZE_MAX/2){errno=ENOMEM;return false;}
    size_t next=capacity?capacity:4096;while(next<size){if(next>SIZE_MAX/2){errno=ENOMEM;return false;}next*=2;}
    char *p=realloc(text,next);if(!p)return false;text=p;capacity=next;return true;
}
static void notes_load(void){
    int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if(fd<0){if(errno!=ENOENT){error("Open notes");load_failed=true;}else strcpy(message,"New note. Ctrl+S saves to disk.");return;}
    existed=true;
    if(fstat(fd,&loaded)||!S_ISREG(loaded.st_mode)){close(fd);strcpy(message,"Choose a regular text file.");load_failed=true;return;}
    for(;;){if(length>SIZE_MAX-4097||!reserve(length+4097)){error("Read notes");load_failed=true;break;}
        ssize_t n=read(fd,text+length,4096);if(n<0&&errno==EINTR)continue;if(n<0){error("Read notes");load_failed=true;break;}if(!n)break;
        if(memchr(text+length,0,n)){strcpy(message,"This file contains binary data and cannot be edited in Notes.");load_failed=true;break;}length+=(size_t)n;
    }
    if(close(fd)&&!load_failed){error("Read notes");load_failed=true;}
    if(text)text[length]=0;
    if(!load_failed)snprintf(message,sizeof(message),"%zu bytes loaded. Ctrl+S saves.",length);
}
static bool unchanged(void){
    struct stat st;if(lstat(path,&st)){if(errno==ENOENT&&!existed)return true;return false;}
    if(!existed||!S_ISREG(st.st_mode)||st.st_ino!=loaded.st_ino||st.st_size!=loaded.st_size||
       st.st_mtim.tv_sec!=loaded.st_mtim.tv_sec||st.st_mtim.tv_nsec!=loaded.st_mtim.tv_nsec){errno=EBUSY;return false;}return true;
}
static bool notes_save(void){
    if(load_failed)return false;if(!unchanged()){strcpy(message,"File changed outside Notes. Reopen it before saving.");return false;}
    char temporary[PATH_MAX];if(snprintf(temporary,sizeof(temporary),"%s.aurora-XXXXXX",path)>=(int)sizeof(temporary)){errno=ENAMETOOLONG;error("Save notes");return false;}
    int fd=mkstemp(temporary);if(fd<0){error("Save notes");return false;}bool good=true;size_t done=0;
    if(existed){struct stat temporary_stat;
        if(fstat(fd,&temporary_stat))good=false;
        /* A filesystem with fixed permissions needs no chmod when they already match. */
        else if((temporary_stat.st_mode&0777)!=(loaded.st_mode&0777)&&fchmod(fd,loaded.st_mode&0777))good=false;
    }
    while(good&&done<length){ssize_t n=write(fd,text+done,length-done);if(n<0&&errno==EINTR)continue;if(n<=0){if(!n)errno=EIO;good=false;break;}done+=(size_t)n;}
    if(good&&fsync(fd))good=false;int saved_errno=errno;if(close(fd)&&good){good=false;saved_errno=errno;}
    if(good&&!unchanged()){good=false;saved_errno=errno;}
    if(good&&rename(temporary,path)){good=false;saved_errno=errno;}
    if(!good){unlink(temporary);errno=saved_errno;error("Save notes");return false;}
    if(lstat(path,&loaded)){error("Verify saved notes");load_failed=true;return false;}existed=true;dirty=false;
    char directory[PATH_MAX];strcpy(directory,path);char *slash=strrchr(directory,'/');if(slash==directory)slash[1]=0;else if(slash)*slash=0;else strcpy(directory,".");
    int dir=open(directory,O_RDONLY|O_DIRECTORY|O_CLOEXEC);if(dir<0||fsync(dir)){error("Saved; directory sync failed");dirty=true;if(dir>=0)close(dir);return false;}close(dir);
    snprintf(message,sizeof(message),"Saved %zu bytes.",length);printf("[64] AURORA NOTES SAVED bytes=%zu path=%s\n",length,path);fflush(stdout);return true;
}
static size_t line_start(size_t at){while(at&&text[at-1]!='\n')at--;return at;}
static size_t line_end(size_t at){while(at<length&&text[at]!='\n')at++;return at;}
#include "aurora_notes.h"
#include "aurora_files_ui.h"
#include "aurora_monitor.h"
#include "aurora_photos.h"
#include "aurora_home.h"
static void files_refresh(void){files_list(path,file_query,file_content);}
static bool child_open(const char *program,const char *argument,const char *extra){
    pid_t pid=fork();if(pid<0){error("Open application");return false;}
    if(!pid){aurora_child_disconnect();if(extra)execl(program,program,argument,extra,(char *)NULL);else execl(program,program,argument,(char *)NULL);perror("Open application");_exit(127);}return true;
}
/* Windows programs and installers open with Wine (wine_install.py); wine start /unix picks exe, msiexec, cmd or the shortcut target. */
static bool windows_file(const char *name){static const char *const kinds[]={".exe",".msi",".lnk",".bat",".cmd",".com"};size_t n=strlen(name);
    for(unsigned i=0;i<sizeof(kinds)/sizeof(*kinds);i++){size_t k=strlen(kinds[i]);if(n>k&&!strcasecmp(name+n-k,kinds[i]))return true;}return false;}
/* Opening: .exe/.com also need the MZ header, so a text file named after a domain (example.com) still opens in Notes. */
static bool windows_program(const char *full){
    if(!windows_file(full))return false;size_t n=strlen(full);if(strcasecmp(full+n-4,".exe")&&strcasecmp(full+n-4,".com"))return true;
    char magic[2];int fd=open(full,O_RDONLY|O_CLOEXEC|O_NONBLOCK|O_NOCTTY);if(fd<0)return false;
    bool program=read(fd,magic,2)==2&&magic[0]=='M'&&magic[1]=='Z';close(fd);return program;
}
static void wine_open(const char *full){
    if(access("/usr/bin/wine",X_OK)){strcpy(message,"Windows programs need Wine: install it with wine_install.py.");return;}
    bool steam=steam_program(full);int session=0;   /* aurora_steam.h: Wine's X11 driver, its options, first program of the session */
    if(steam){int allowed=steam_start_allowed(&session);if(allowed){snprintf(message,sizeof(message),"%s",allowed==-EBUSY?STEAM_BUSY_TEXT:STEAM_NO_X11_TEXT);return;}}
    pid_t pid=fork();if(pid<0){error("Start Windows program");return;}
    if(!pid){aurora_child_disconnect();if(chdir(path)){}setsid();
        if(steam){steam_child_setup(session);execl("/usr/bin/wine","wine",full,STEAM_OPTION_1,STEAM_OPTION_2,(char *)NULL);perror("Start Steam");_exit(127);}
        execl("/usr/bin/wine","wine","start","/unix",full,(char *)NULL);perror("Start Windows program");_exit(127);}
    printf("[64] AURORA FILES WINE pid=%ld path=%s\n",(long)pid,full);fflush(stdout);strcpy(message,"Starting the Windows program with Wine...");
}
static void files_open(void){
    if(selected>=entry_count)return;char full[PATH_MAX];if(snprintf(full,sizeof(full),"%s/%s",path,entries[selected])>=(int)sizeof(full)){errno=ENAMETOOLONG;error("Open file");return;}
    struct stat st;if(stat(full,&st)){error("Open file");return;}
    if(S_ISDIR(st.st_mode)){files_navigate(full,0);return;}
    if(!S_ISREG(st.st_mode)){strcpy(message,"This item is not a regular file or folder.");return;}
    if(windows_program(full)){wine_open(full);return;}
    size_t n=strlen(full);
    /* Android apps (.apk): the Android disk's android-session installs them (it starts Android first when needed) */
    if(n>=4&&!strcasecmp(full+n-4,".apk")){
        static const char session[]="/android/nexus/bin/android-session";
        if(access(session,X_OK)){strcpy(message,"Android apps need the Android disk: install it with android_install.py.");return;}
        if(child_open(session,"install",full)){printf("[64] AURORA FILES APK path=%s\n",full);fflush(stdout);strcpy(message,"Installing the Android app...");}
        return;}if(n>=4&&!strcasecmp(full+n-4,".deb")){if(child_open("/bin/xdg-open",full,NULL))strcpy(message,"Opened application installer.");}
    else {
        enum file_type kind=file_type_of(full,&st);
        if (kind==FILE_IMAGE) {
            if (child_open("/bin/aurora-app","photos",full)) strcpy(message,"Opened image in Photos.");
            return;
        }
        if (kind==FILE_ZIP || kind==FILE_RAR) {
            file_settings(F_EXTRACT,entries[selected]);
            char *dot=strrchr(file_input,'.');
            if (dot && dot!=file_input) *dot=0;
            return;
        }
        if (kind==FILE_MACH) {strcpy(message,"Mach-O program. macOS apps cannot run on NexusOS.");return;}
        if (kind==FILE_NATIVE || kind==FILE_APPIMAGE) {
            if (access(full,X_OK)) {strcpy(message,"This program has no execute permission.");return;}
            if (child_open("/bin/aurora-app","runfile",full)) strcpy(message,"Review the command in Terminal before running.");
        } else if (kind==FILE_ELF) strcpy(message,"Expected an x86-64 ELF executable with an entry point.");
        else if (kind==FILE_BINARY || kind==FILE_SPECIAL) strcpy(message,"No viewer available. Choose Info to inspect this item.");
        else if (child_open("/bin/aurora-app","notes",full)) strcpy(message,"Opened file in Notes.");
    }
}
static void files_parent(void){
    char folder[PATH_MAX];strcpy(folder,path);
    char *slash=strrchr(folder,'/');
    if(slash&&slash!=folder)*slash=0;else strcpy(folder,"/");
    const char *name=strrchr(path,'/');
    char leaf[NAME_MAX+1];snprintf(leaf,sizeof(leaf),"%s",name?name+1:"");
    if(files_navigate(folder,0))file_select(leaf);
}
static void files_draw(int id,int a,int b,int c,int d){
    (void)a;(void)b;(void)c;(void)d;int x,y,w,h;window_content_px(id,&x,&y,&w,&h);appui_px_fill(x,y,w,h,APPUI_BG);
    places_draw(x,y,h-28,path);x+=PLACES_WIDTH;w-=PLACES_WIDTH;
    files_toolbar(x,y,w);
    view_rows=(h-FILE_TOP-30)/FILE_ROW;if(view_rows<1)view_rows=1;if(selected<(size_t)scroll)scroll=(int)selected;if(selected>=(size_t)(scroll+view_rows))scroll=(int)selected-view_rows+1;
    for(int r=0;r<view_rows&&(size_t)(scroll+r)<entry_count;r++){
        size_t n=(size_t)(scroll+r);bool directory=n<folder_count;
        appui_px_row(x+8,y+FILE_TOP+r*FILE_ROW,w-16,26,n==selected);ui_icon(directory?ICON_FOLDER:windows_file(entries[n])?ICON_GENERIC:ICON_NOTES,x+14,y+FILE_TOP+2+r*FILE_ROW,20);
        appui_px_text(x+44,y+FILE_TOP+2+r*FILE_ROW,entries[n],APPUI_F_BODY,APPUI_TEXT);
    }
    appui_px_sep(x,y+h-28,w);appui_px_text(x+12,y+h-22,message,APPUI_F_SMALL,APPUI_SUBTLE);
}
static void append_output(const char *data,size_t n){
    size_t limit=sizeof(output)-1;if(n>=limit){data+=n-limit;n=limit;output_len=0;}if(n>limit-output_len){size_t remove=n-(limit-output_len);memmove(output,output+remove,output_len-remove);output_len-=remove;}
    memcpy(output+output_len,data,n);output_len+=n;output[output_len]=0;
}
/* Command arguments support quotes and escapes; shell expansion is intentionally absent. */
static int arguments(char *line,char **argv,size_t max){
    char *read=line,*write=line;size_t n=0;
    while(*read){while(*read==' '||*read=='\t')read++;if(!*read)break;if(n+1>=max){errno=E2BIG;return -1;}argv[n++]=write;char quote=0;
        while(*read&&(quote||(*read!=' '&&*read!='\t'))){char ch=*read++;if(ch=='\\'&&quote!='\''){if(!*read){errno=EINVAL;return -1;}*write++=*read++;}
            else if(ch=='\''||ch=='"'){if(quote==ch)quote=0;else if(!quote)quote=ch;else *write++=ch;}else *write++=ch;}
        if(quote){errno=EINVAL;return -1;}if(*read)read++;*write++=0;
    }argv[n]=NULL;return (int)n;
}
#include "aurora_isolate.h"
#include "aurora_cloud.h"
static void builtin(int argc,char **argv){
    if(!strcmp(argv[0],"cloud"))exit(cloud_main(argc-1,argv+1));
    if(!strcmp(argv[0],"isolate"))exit(isolate_run(argv+1));
    if(!strcmp(argv[0],"pwd")){char cwd[PATH_MAX];if(!getcwd(cwd,sizeof(cwd))){perror("pwd");exit(1);}puts(cwd);exit(0);}
    if(!strcmp(argv[0],"echo")){for(int i=1;i<argc;i++)printf("%s%s",i>1?" ":"",argv[i]);putchar('\n');exit(0);}
    if(!strcmp(argv[0],"ls")){if(argc>2){fputs("Usage: ls [directory]\n",stderr);exit(2);}DIR *dir=opendir(argc==2?argv[1]:".");if(!dir){perror("ls");exit(1);}int error_code=0;
        for(;;){errno=0;struct dirent *entry=readdir(dir);if(!entry){error_code=errno;break;}if(strcmp(entry->d_name,".")&&strcmp(entry->d_name,".."))puts(entry->d_name);}
        if(closedir(dir)&&!error_code)error_code=errno;if(error_code){errno=error_code;perror("ls");exit(1);}exit(0);}
    if(!strcmp(argv[0],"cat")){if(argc!=2){fputs("Usage: cat FILE\n",stderr);exit(2);}int fd=open(argv[1],O_RDONLY);if(fd<0){perror("cat");exit(1);}char data[4096];
        for(;;){ssize_t n=read(fd,data,sizeof(data));if(n<0&&errno==EINTR)continue;if(n<0){perror("cat");exit(1);}if(!n)break;size_t done=0;while(done<(size_t)n){ssize_t w=write(1,data+done,(size_t)n-done);if(w<0&&errno==EINTR)continue;if(w<=0){perror("cat");exit(1);}done+=(size_t)w;}}close(fd);exit(0);}
    execvp(argv[0],argv);perror(argv[0]);_exit(127);
}
#include "aurora_tty.h"
static void terminal_run(void){
    if(worker>0){
        if(worker_input<0){strcpy(message,"The running process has closed its input.");return;}
        command[command_len]='\n';ssize_t sent=write(worker_input,command,command_len+1);command[command_len]=0;
        if(sent!=(ssize_t)command_len+1){if(sent<0)error("Send input");else strcpy(message,"Input was only partly accepted; remaining text was kept.");if(sent>0){memmove(command,command+sent,command_len-(size_t)sent);command_len-=(size_t)sent;}return;}
        append_output(command,command_len);append_output("\n",1);command_len=0;command[0]=0;return;
    }
    if(worker_output>=0){strcpy(message,"Finishing the previous command's output...");return;}
    if(!command_len)return;append_output("$ ",2);append_output(command,command_len);append_output("\n",1);
    char copy[sizeof(command)],*args[128];strcpy(copy,command);int argc=arguments(copy,args,128);
    if(argc<0){error("Parse command");return;}command[0]=0;command_len=0;if(!argc)return;
    if(!strcmp(args[0],"shell")&&argc==1){tty_start(0);return;}
    if(!strcmp(args[0],"help")){const char *help="pwd, cd [dir], ls [dir], cat FILE, echo TEXT, clear; or an executable path.\ncloud help shows file transfers and provider setup. Open Shell for nexus-cloud.\nisolate PROGRAM uses private network and IPC. Files stay shared.\nUse nexus-run /bin/busybox sh in Open Shell with the BusyBox root installed.\nType shell for an interactive PTY with pipes, redirection and shell expansion. Type exit to return.\nCtrl+C interrupts the child; Ctrl+D closes its input.\n";append_output(help,strlen(help));return;}
    if(!strcmp(args[0],"clear")){output_len=0;output[0]=0;return;}
    if(!strcmp(args[0],"cd")){if(argc>2){strcpy(message,"Usage: cd [directory]");return;}if(chdir(argc==2?args[1]:getenv("HOME")&&getenv("HOME")[0]=='/'?getenv("HOME"):"/home/nexus"))error("cd");else{char cwd[PATH_MAX];if(getcwd(cwd,sizeof(cwd)))snprintf(message,sizeof(message),"Folder: %.220s",cwd);}return;}
    int in[2],out[2];if(pipe2(in,O_CLOEXEC)){error("Create input channel");return;}if(pipe2(out,O_CLOEXEC)){close(in[0]);close(in[1]);error("Create output channel");return;}
    if(fcntl(in[1],F_SETFL,O_NONBLOCK)||fcntl(out[0],F_SETFL,O_NONBLOCK)){int e=errno;close(in[0]);close(in[1]);close(out[0]);close(out[1]);errno=e;error("Configure process channels");return;}
    fflush(NULL);pid_t pid=fork();if(pid<0){int e=errno;close(in[0]);close(in[1]);close(out[0]);close(out[1]);errno=e;error("Start command");return;}
    if(!pid){aurora_child_disconnect();close(in[1]);close(out[0]);if(dup2(in[0],0)!=0||dup2(out[1],1)!=1||dup2(out[1],2)!=2)_exit(125);if(in[0]>2)close(in[0]);if(out[1]>2)close(out[1]);signal(SIGPIPE,SIG_DFL);builtin(argc,args);}
    close(in[0]);close(out[1]);worker=pid;worker_input=in[1];worker_output=out[0];strcpy(message,"Process running. Type a line and press Enter to send input.");
    printf("[64] AURORA COMMAND pid=%ld name=%s\n",(long)pid,args[0]);fflush(stdout);
}
static void terminal_key(int id,char key){(void)id;
    if(tty){tty_key((unsigned char)key);return;}
    if(key==3){if(worker>0){if(kill(worker,SIGINT))error("Interrupt process");else strcpy(message,"Interrupt sent.");}else{command_len=0;command[0]=0;}return;}
    if(key==4){if(worker_input>=0){close(worker_input);worker_input=-1;strcpy(message,"Process input closed.");}return;}
    if(key==27 && worker<0){command_len=0;command[0]=0;strcpy(message,"Command cleared.");return;}
    if(key=='\n'){terminal_run();return;}if(key=='\b'){if(command_len)command[--command_len]=0;return;}
    if(key>=32&&key<127){if(command_len<sizeof(command)-2){command[command_len++]=key;command[command_len]=0;}else strcpy(message,"Command line is full.");}
}
static void terminal_draw(int id,int a,int b,int c,int d){
    (void)a;(void)b;(void)c;(void)d;int x,y,w,h;window_content_px(id,&x,&y,&w,&h);appui_px_fill(x,y,w,h,0x17191f);
    if(tty){tty_draw(x,y,w,h);return;}
    view_cols=(w-24)/8;if(view_cols<1)view_cols=1;view_rows=(h-90)/16;if(view_rows<1)view_rows=1;
    size_t lines=1,col=0;for(size_t i=0;i<output_len;i++){if(output[i]=='\n'||++col>=(size_t)view_cols){lines++;col=0;}}
    size_t first=lines>(size_t)view_rows?lines-view_rows:0,row=0;col=0;
    for(size_t i=0;i<output_len;i++){
        unsigned char ch=(unsigned char)output[i];if(ch!='\n'&&row>=first&&row-first<(size_t)view_rows)ui_cell_glyph(x+12+(int)col*8,y+10+(int)(row-first)*16,ch>=32?ch:' ',0xd8e5d9,0x17191f);
        if(ch=='\n'||++col>=(size_t)view_cols){row++;col=0;}
    }
    appui_px_sep(x,y+h-72,w);appui_px_text(x+12,y+h-65,worker>0?"stdin >":"$",APPUI_F_BODY,APPUI_GREEN);
    size_t visible=(size_t)(view_cols-8);if(view_cols<9)visible=1;const char *input=command+(command_len>visible?command_len-visible:0);appui_px_text(x+76,y+h-65,input,APPUI_F_BODY,APPUI_TEXT);
    appui_px_text(x+12,y+h-39,message,APPUI_F_SMALL,APPUI_SUBTLE);appui_px_text(x+12,y+h-20,"Type help for commands or shell for pipelines and interactive programs.",APPUI_F_SMALL,0xb4becc);
    if(worker<0&&worker_output<0)appui_px_button(x+w-136,y+h-37,124,30,"Open Shell",true);
}
static void help_draw(int id,int a,int b,int c,int d){
    (void)a;(void)b;(void)c;(void)d;int x,y,w,h;window_content_px(id,&x,&y,&w,&h);appui_px_fill(x,y,w,h,APPUI_BG);
    const char *lines[]={"NexusOS Aurora","Your desktop and Chrome run on the NexusOS custom kernel.","Use the Dock or Launchpad to open apps. Alt+Tab switches windows.","Window buttons: close, minimize, maximize. Drag the title to move.","Chrome downloads: Ctrl+J, open a supported .deb, Install, Run.","Notes saves with Ctrl+S. Ctrl+D then Enter discards unsaved edits.","In Files use Ctrl+L for a path, Ctrl+F to find and Ctrl+B for Trash.","Choose Open Shell in Terminal for history and pipes.","In Photos use R to rotate, + to zoom and F to fit.","In Nexus Home use numbers 1 to 8 to launch apps.","Application compatibility and browser sandbox protections remain incomplete."};
    for(size_t i=0;i<sizeof(lines)/sizeof(lines[0]);i++)appui_px_text(x+18,y+18+(int)i*34,lines[i],i?APPUI_F_BODY:APPUI_F_TITLE,i?APPUI_SUBTLE:APPUI_TEXT);
}
static const char* home_dir(void){const char* h=getenv("HOME");return h&&h[0]=='/'&&strlen(h)<200?h:"/home/nexus";}   /* the session user's (aurora_session.h) */
int aurora_extra_open(const char *name,const char *requested){
    strcpy(message,"");if(!strcmp(name,"notes")){tool=NOTES;if(!reserve(1))return -1;text[0]=0;
        static char notes_file[256];snprintf(notes_file,sizeof(notes_file),"%s/notes.txt",home_dir());const char *file=requested?requested:notes_file;if(strlen(file)>=sizeof(path)){errno=ENAMETOOLONG;error("Open notes");load_failed=true;}else{strcpy(path,file);notes_load();}
        int id=window_create("Notes",0,0,88,36,notes_draw,notes_key);
        if(id>=0)window_set_on_click(id,notes_click);
        return id;
    }
    if(!strcmp(name,"photos")){tool=PHOTOS;return photos_open(requested);}
    if(!strcmp(name,"home")){tool=HOME;return home_open();}
    if(!strcmp(name,"monitor")){tool=MONITOR;return monitor_open();}
    if(!strcmp(name,"files")){tool=FILES;const char *folder=requested?requested:home_dir();if(!realpath(folder,path)){snprintf(path,sizeof(path),"%s",home_dir());error("Open folder");}files_refresh();int id=window_create("Files",0,0,94,38,files_draw,files_key);window_set_on_click(id,files_click);return id;}
    if(!strcmp(name,"terminal")||!strcmp(name,"shell")||!strcmp(name,"runfile")){
        tool=TERMINAL;
        if(!strcmp(name,"runfile")){
            struct stat st;
            if(!requested || lstat(requested,&st) || !S_ISREG(st.st_mode))return -1;
            enum file_type kind=file_type_of(requested,&st);
            if((kind!=FILE_NATIVE && kind!=FILE_APPIMAGE) || access(requested,X_OK))return -1;
            if(launch_command(command,sizeof(command),requested,kind))return -1;
            command_len=strlen(command);
            char dir[PATH_MAX];strcpy(dir,requested);
            char *p=strrchr(dir,'/');p[p==dir?1:0]=0;
            if(chdir(dir))return -1;
            strcpy(message,kind==FILE_APPIMAGE?"AppImage. Enter extracts and runs this file. Esc cancels.":"Check the path. Enter runs the program. Esc cancels.");
        }else if(chdir(requested?requested:home_dir()))error("Open working folder");
        else strcpy(message,"Ready. Commands run as native processes.");
        signal(SIGPIPE,SIG_IGN);
        int id=window_create("Terminal",0,0,110,36,terminal_draw,terminal_key);
        if(id>=0){
            window_set_on_click(id,tty_click);
            if(!strcmp(name,"shell"))tty_start(id);
        }
        return id;
    }
    if(!strcmp(name,"help")||!strcmp(name,"about")){tool=HELP;return window_create("About NexusOS",0,0,110,29,help_draw,NULL);}return -1;
}
bool aurora_extra_tick(void){
    if(tool==HOME)return home_tick();
    if(tool==MONITOR)return monitor_tick();
    if(tty)return tty_tick();
    bool changed=false;
    if(worker_output>=0){char data[4096];for(int i=0;i<16;i++){ssize_t n=read(worker_output,data,sizeof(data));if(n>0){append_output(data,(size_t)n);changed=true;continue;}if(n<0&&errno==EINTR)continue;if(!n||(n<0&&errno!=EAGAIN&&errno!=EWOULDBLOCK)){close(worker_output);worker_output=-1;}break;}}
    if(worker>0){int status;pid_t done=waitpid(worker,&status,WNOHANG);if(done==worker){int code=WIFEXITED(status)?WEXITSTATUS(status):128+WTERMSIG(status);snprintf(message,sizeof(message),"Process exited with status %d.",code);printf("[64] AURORA COMMAND DONE status=%d\n",code);fflush(stdout);worker=-1;if(worker_input>=0)close(worker_input);worker_input=-1;changed=true;}}
    else if(tool==FILES){if(places_tick())changed=true;int status;pid_t pid;while((pid=waitpid(-1,&status,WNOHANG))>0){if(file_complete(pid,status)){changed=true;continue;}if(!WIFEXITED(status)||WEXITSTATUS(status)){snprintf(message,sizeof(message),"Application closed with status %d.",WIFEXITED(status)?WEXITSTATUS(status):128+WTERMSIG(status));}changed=true;}}
    return changed;
}
bool aurora_extra_close(void){
    if(tool==FILES&&file_job>0){strcpy(message,"Wait for the current file operation to finish.");return false;}
    if(tool==NOTES&&dirty&&!discard){note.confirm=false;strcpy(message,"Unsaved changes. Ctrl+S saves. Ctrl+D then Enter discards.");return false;}
    if(tool==TERMINAL&&worker>0){strcpy(message,"Process is still running. Ctrl+C interrupts; Ctrl+D closes its input.");return false;}return true;
}
void aurora_extra_scroll(int direction){
    if(tool==NOTES){notes_scroll(direction);return;}
    if(tool==PHOTOS){photos_scroll(direction);return;}
    if(tool==MONITOR){monitor_scroll(direction);return;}
    if(tool==FILES&&(file_prompt||file_job>0))return;
    if(tty&&!tty->alternate){tty->offset=vt_limit(tty->offset-direction,tty->history);return;}
    if(tool==FILES&&entry_count){long next=(long)selected+direction;if(next<0)next=0;if((size_t)next>=entry_count)next=(long)entry_count-1;selected=(size_t)next;}}
void aurora_extra_cleanup(void){if(tool==NOTES)notes_cleanup();if(tool==PHOTOS)photos_cleanup();if(tool==MONITOR)monitor_cleanup();tty_cleanup();free_entries();free(text);if(worker_input>=0)close(worker_input);if(worker_output>=0)close(worker_output);}
