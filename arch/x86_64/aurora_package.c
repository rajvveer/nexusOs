/* The package window (aurora-app package FILE.deb): checks a downloaded Debian package, installs its files into the
 * user's own Applications folder (nexus-install) and runs the programs in it. /bin/xdg-open opens it (nexus_open.c).
 * Everything that reads the package runs in a child process; closing the window lets a running step finish.
 * "[64] INSTALLER ..." lines: tests/test_installer_ui.py, test_chrome_installer.py. */
#define _GNU_SOURCE
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_apps.h"
#include "aurora_filekit.h"
#include "aurora_host.h"
#include "aurora_ui.h"
#include "local_file.h"
#include "../../kernel/crypto.h"
#include "../../kernel/window.h"

enum phase {CHECKING,READY,INSTALLING,INSTALLED,RUNNING,FINISHED,FAILED};
enum operation {HASH_PACKAGE,INSTALL_PACKAGE,RUN_PROGRAM};
static enum phase phase=CHECKING;
static enum operation operation;
static char package[PATH_MAX],bundle[PATH_MAX],digest[65],message[256]="Checking the package...";
static char output[32768];static size_t output_size;static bool output_truncated;
static int apps_fd=-1,bundle_fd=-1;
static char** programs;static size_t program_count,selected;
static pid_t worker=-1;static int worker_fd=-1,worker_status;static bool working,worker_done,closing;
void aurora_child_disconnect(void);
extern char** environ;
static void fail(const char* text){snprintf(message,sizeof(message),"%s",text);phase=FAILED;app_redraw();dprintf(2,"[64] INSTALLER ERROR %s\n",text);}
static int applications(void){
    int fd=open("/",O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);if(fd<0)return -1;
    const char* parts[]={"home","nexus","Applications"};
    for(unsigned i=0;i<3;i++){
        if(i==2&&mkdirat(fd,parts[i],0700)&&errno!=EEXIST){close(fd);return -1;}
        int next=openat(fd,parts[i],O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);close(fd);if(next<0)return -1;fd=next;
    }
    return fd;
}
static int relative_open(int root,const char* path){
    if(!*path||*path=='/'||strlen(path)>=PATH_MAX){errno=EINVAL;return -1;}
    char copy[PATH_MAX];strcpy(copy,path);int fd=fcntl(root,F_DUPFD_CLOEXEC,3);if(fd<0)return -1;
    char* part=copy;
    for(;;){char* slash=strchr(part,'/');if(slash)*slash=0;
        if(!*part||!strcmp(part,".")||!strcmp(part,"..")){close(fd);errno=EINVAL;return -1;}
        int next=openat(fd,part,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|(slash?O_DIRECTORY:0));close(fd);if(next<0)return -1;
        if(!slash)return next;fd=next;part=slash+1;
    }
}
static int executable(int fd){
    struct stat st;Elf64_Ehdr header;
    if(fstat(fd,&st))return -1;if(!S_ISREG(st.st_mode))return 0;
    ssize_t size=pread(fd,&header,sizeof(header),0);if(size<0)return -1;
    return size==sizeof(header)&&
        !memcmp(header.e_ident,ELFMAG,SELFMAG)&&header.e_ident[EI_CLASS]==ELFCLASS64&&header.e_ident[EI_DATA]==ELFDATA2LSB&&
        header.e_machine==EM_X86_64&&(header.e_type==ET_EXEC||header.e_type==ET_DYN)&&header.e_entry;
}
static int program_open(const char* relative){
    char full[PATH_MAX];if(snprintf(full,sizeof(full),"%s/%s",bundle,relative)>=(int)sizeof(full)){errno=ENAMETOOLONG;return -1;}
    char* real=realpath(full,NULL);if(!real)return -1;size_t prefix=strlen(bundle);
    if(strncmp(real,bundle,prefix)||real[prefix]!='/'){free(real);errno=EACCES;return -1;}
    int fd=relative_open(bundle_fd,real+prefix+1);free(real);
    if(fd>=0){int type=executable(fd);if(type<=0){int error=type<0?errno:ENOEXEC;close(fd);errno=error;return -1;}}return fd;
}
static bool scan_programs(int directory,const char* prefix){
    int copy=openat(directory,".",O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);if(copy<0)return false;
    DIR* dir=fdopendir(copy);if(!dir){close(copy);return false;}bool success=true;
    for(;;){errno=0;struct dirent* entry=readdir(dir);if(!entry){if(errno)success=false;break;}
        if(!strcmp(entry->d_name,".")||!strcmp(entry->d_name,".."))continue;
        char relative[PATH_MAX];if(snprintf(relative,sizeof(relative),"%s%s%s",prefix,*prefix?"/":"",entry->d_name)>=(int)sizeof(relative)){success=false;errno=ENAMETOOLONG;break;}
        struct stat st;if(fstatat(directory,entry->d_name,&st,AT_SYMLINK_NOFOLLOW)){success=false;break;}
        if(S_ISDIR(st.st_mode)){
            int child=openat(directory,entry->d_name,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);if(child<0){success=false;break;}
            success=scan_programs(child,relative);close(child);if(!success)break;
        }else if(S_ISREG(st.st_mode)||S_ISLNK(st.st_mode)){
            int fd=program_open(relative);if(fd<0){if(errno==ENOEXEC||errno==ENOENT||errno==ELOOP||errno==EACCES)continue;success=false;break;}close(fd);
            if(program_count>=SIZE_MAX/sizeof(*programs)-1){success=false;errno=ENOMEM;break;}
            char** next=realloc(programs,(program_count+1)*sizeof(*programs));if(!next){success=false;break;}programs=next;
            programs[program_count]=strdup(relative);if(!programs[program_count]){success=false;break;}program_count++;
        }
    }
    int error=errno;if(closedir(dir)&&success)return false;errno=error;return success;
}
static int compare_programs(const void* a,const void* b){return strcmp(*(char* const*)a,*(char* const*)b);}
static bool receipt_matches(int fd){
    int receipt=openat(fd,NEXUS_PACKAGE_RECEIPT,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);if(receipt<0)return false;
    char text[66];struct stat st;bool good=!fstat(receipt,&st)&&S_ISREG(st.st_mode)&&st.st_size==65&&read(receipt,text,sizeof(text))==65&&
        !memcmp(text,digest,64)&&text[64]=='\n';close(receipt);return good;
}
static bool load_installed(void){
    bundle_fd=openat(apps_fd,digest,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);if(bundle_fd<0)return false;
    if(!receipt_matches(bundle_fd)){close(bundle_fd);bundle_fd=-1;errno=EEXIST;return false;}
    if(!scan_programs(bundle_fd,""))return false;
    qsort(programs,program_count,sizeof(*programs),compare_programs);selected=0;phase=INSTALLED;
    snprintf(message,sizeof(message),program_count?"Installed. Choose a program to open.":"The files are installed. There is no 64-bit program among them.");
    printf("[64] INSTALLER READY TO RUN programs=%zu bundle=%s\n",program_count,bundle);fflush(stdout);return true;
}
static void hash_package(void){
    int fd=open(package,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);struct stat st;
    if(fd<0||fstat(fd,&st)){perror("Open package");_exit(1);}
    if(!S_ISREG(st.st_mode)){dprintf(2,"Choose a regular local package file.\n");_exit(1);}
    uint8_t data[65536],hash[32];ssize_t first=read(fd,data,8);
    if(first!=8||memcmp(data,"!<arch>\n",8)){dprintf(2,"This is not a supported Debian package.\n");_exit(1);}
    sha256_ctx_t context;sha256_init(&context);sha256_update(&context,data,8);uint64_t total=8;
    for(;;){ssize_t n=read(fd,data,sizeof(data));if(n<0&&errno==EINTR)continue;if(n<0){perror("Read package");_exit(1);}if(!n)break;sha256_update(&context,data,n);total+=n;}
    if(total!=(uint64_t)st.st_size||close(fd)){dprintf(2,"The package changed while it was being checked.\n");_exit(1);}
    sha256_final(&context,hash);char hex[66];for(unsigned i=0;i<32;i++){hex[i*2]="0123456789abcdef"[hash[i]>>4];hex[i*2+1]="0123456789abcdef"[hash[i]&15];}hex[64]='\n';hex[65]=0;
    if(write(1,hex,65)!=65)_exit(1);_exit(0);
}
static void launch_program(void){
    int fd=program_open(programs[selected]);if(fd<0){perror("Open installed program");_exit(126);}
    const char* name=strrchr(programs[selected],'/');name=name?name+1:programs[selected];
    char* args[]={(char*)name,NULL,NULL,NULL,NULL,NULL,NULL};
    char profile[PATH_MAX];
    if(!strcmp(programs[selected],"opt/google/chrome/chrome")){
        /* The verified Chrome backend on this hardware is software Wayland; other ELF programs use their normal arguments. */
        snprintf(profile,sizeof(profile),"--user-data-dir=/home/nexus/chrome-package-%s",digest);
        args[1]="--ozone-platform=wayland";args[2]="--disable-gpu";args[3]="--no-first-run";args[4]="--ipc-connection-timeout=120";args[5]=profile;
    }
    if(fchdir(bundle_fd)){perror("Open application folder");_exit(126);}
    fexecve(fd,args,environ);perror("Launch installed program");_exit(126);
}
static void start_job(enum operation op){
    if(working||closing)return;int pipefd[2];if(pipe2(pipefd,O_CLOEXEC)){fail("Could not create the worker channel.");return;}
    int read_fd=fcntl(pipefd[0],F_DUPFD_CLOEXEC,3),write_fd=fcntl(pipefd[1],F_DUPFD_CLOEXEC,3);close(pipefd[0]);close(pipefd[1]);
    if(read_fd<0||write_fd<0){if(read_fd>=0)close(read_fd);if(write_fd>=0)close(write_fd);fail("Could not prepare worker descriptors.");return;}
    pipefd[0]=read_fd;pipefd[1]=write_fd;
    if(fcntl(pipefd[0],F_SETFL,O_NONBLOCK)){close(pipefd[0]);close(pipefd[1]);fail("Could not read worker output.");return;}
    fflush(stdout);pid_t pid=fork();if(pid<0){close(pipefd[0]);close(pipefd[1]);fail("Could not start the worker.");return;}
    if(!pid){
        aurora_child_disconnect();if(dup2(pipefd[1],1)!=1||dup2(pipefd[1],2)!=2)_exit(125);close(pipefd[0]);close(pipefd[1]);
        int null=open("/dev/null",O_RDONLY);if(null<0||dup2(null,0)!=0)_exit(125);if(null)close(null);
        if(op==HASH_PACKAGE)hash_package();
        if(op==INSTALL_PACKAGE){execl("/bin/nexus-install","nexus-install",package,bundle,digest,(char*)NULL);perror("Start installer");_exit(125);}
        launch_program();
    }
    close(pipefd[1]);worker_fd=pipefd[0];
    worker=pid;working=true;worker_done=false;operation=op;output_size=0;output[0]=0;output_truncated=false;
    phase=op==HASH_PACKAGE?CHECKING:op==INSTALL_PACKAGE?INSTALLING:RUNNING;
    snprintf(message,sizeof(message),op==HASH_PACKAGE?"Checking the package...":op==INSTALL_PACKAGE?"Installing...":"The program is running.");app_redraw();
    printf("[64] INSTALLER JOB %d pid=%ld\n",op,(long)pid);fflush(stdout);
}
static void append_output(const char* data,size_t n){
    const size_t limit=sizeof(output)-1;if(n>=limit){data+=n-limit;n=limit;output_size=0;output_truncated=true;}
    if(n>limit-output_size){size_t remove=n-(limit-output_size);memmove(output,output+remove,output_size-remove);output_size-=remove;output_truncated=true;}
    memcpy(output+output_size,data,n);output_size+=n;output[output_size]=0;app_redraw();
}
static void finish_job(void){
    working=false;worker=-1;int code=WIFEXITED(worker_status)?WEXITSTATUS(worker_status):128+WTERMSIG(worker_status);
    printf("[64] INSTALLER JOB DONE %d status=%d output_bytes=%zu\n",operation,code,output_size);fflush(stdout);
    if(closing)return;
    if(operation==HASH_PACKAGE){
        if(code||output_size!=65||output[64]!='\n'){fail("This package cannot be read.");return;}
        for(unsigned i=0;i<64;i++)if(local_hex(output[i])<0){fail("Invalid package checksum result.");return;}
        memcpy(digest,output,64);digest[64]=0;snprintf(bundle,sizeof(bundle),"/home/nexus/Applications/%s",digest);
        output_size=0;output[0]=0;apps_fd=applications();if(apps_fd<0){fail("Your Applications folder cannot be opened.");return;}
        if(load_installed())return;
        if(errno!=ENOENT){fail("This package is already installed, but its files were changed. Nothing was touched.");return;}
        phase=READY;strcpy(message,"This package can be installed.");puts("[64] INSTALLER PACKAGE READY");fflush(stdout);
    }else if(operation==INSTALL_PACKAGE){
        if(code){fail("It could not be installed.");return;}
        if(!load_installed()){fail("The installed files cannot be opened.");return;}
        output_size=0;output[0]=0;
    }else{phase=FINISHED;snprintf(message,sizeof(message),code?"The program ended with code %d. Its output is below.":"The program has finished.",code);}
    app_redraw();
}
static void job_events(void){
    if(!working)return;
    if(worker_fd>=0){char data[4096];for(;;){ssize_t n=read(worker_fd,data,sizeof(data));if(n>0){append_output(data,n);continue;}if(n<0&&errno==EINTR)continue;
        if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK))break;
        if(n<0){const char error[]="\nCould not read all worker output.\n";append_output(error,sizeof(error)-1);}close(worker_fd);worker_fd=-1;break;}}
    if(!worker_done){pid_t result=waitpid(worker,&worker_status,WNOHANG);if(result==worker)worker_done=true;else if(result<0&&errno!=EINTR){worker_status=125<<8;worker_done=true;}}
    if(worker_done&&worker_fd<0)finish_job();
}

/* ---- window ---- */
enum { PRIMARY = 1, CLOSE, PROGRAM, LIST_BAR, OUT_BAR };
enum { ROW = 46, FOOT = 62 };
static struct ui_scroll list_scroll, out_scroll; static int list_y, list_h, out_y, out_h, out_total, win_w, win_h; static char title[128], facts[160];
static bool primary_enabled(void) { return phase == READY || ((phase == INSTALLED || phase == FINISHED) && program_count); }
static void activate(void) { if (closing || !primary_enabled()) return; if (phase == READY) start_job(INSTALL_PACKAGE); else start_job(RUN_PROGRAM); }
static void read_name(void) {   /* NAME_VERSION_ARCH.deb */
    const char* leaf = strrchr(package, '/'); leaf = leaf ? leaf + 1 : package; snprintf(title, sizeof(title), "%.120s", leaf); char size[32] = "", version[64] = ""; struct stat st; if (!stat(package, &st)) file_size_text(size, sizeof(size), st.st_size);
    char* dot = strrchr(title, '.'); if (dot && !strcasecmp(dot, ".deb")) *dot = 0;
    char* a = strchr(title, '_'); if (a) { *a++ = 0; char* b = strchr(a, '_'); if (b) *b = 0; snprintf(version, sizeof(version), "Version %.50s", a); }
    snprintf(facts, sizeof(facts), "%s%s%s", version, version[0] && size[0] ? "  \xC2\xB7  " : "", size);
}
static void draw_output(int x, int y, int w, int h) {
    ui_txt(x, y + 8, output_truncated ? "Recent output" : phase == FAILED ? "Details" : "Program output", 13, 0, UI_SUB); y += 24; h -= 24; out_y = y; out_h = h; ui_box(x, y, w, h, 8, 0x141518);
    if (!output_size) { ui_txt(x + 14, y + 20, phase == RUNNING ? "Nothing yet" : "None", 13, 0, UI_FAINT); return; }
    ui_scroll_range(&out_scroll, h - 16, out_total); ui_clip(x + 10, y + 8, w - 26, h - 16); int row = 0;
    for (const char* s = output; *s; row++) { int n = (int)strcspn(s, "\n"), ry = y + 8 + row * 18 - (int)out_scroll.pos; if (ry > y - 18 && ry < y + h) ui_txt_n(x + 12, ry + 9, s, n > 300 ? 300 : n, 12, 0, 0xC9CBD2); s += n; if (*s) s++; }
    ui_unclip(); if (row * 18 != out_total) { bool end = out_scroll.target >= out_scroll.max; out_total = row * 18; if (end) out_scroll.target = 1e9; app_redraw(); } ui_scrollbar(UI_ID(OUT_BAR, 0), x + w - 13, y + 4, h - 8, &out_scroll);
}
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int w, h; window_content_px(id, NULL, NULL, &w, &h); win_w = w; win_h = h; int x = 28, cw = w - 56, y = UI_HEADER + 24; list_h = out_h = 0;
    ui_txt_fit(UI_LIGHTS + 6, 26, w - UI_LIGHTS - 30, "Package", 16, 1, UI_TEXT); ui_hair(0, UI_HEADER - 1, w);
    ui_grad(x, y, 72, 72, 17, 0xF0A73A, 0xB4690E); ui_glyph(G_PACKAGE, x + 16, y + 16, 40, 0xFFFFFF); ui_txt_fit(x + 90, y + 24, cw - 90, title, 22, 1, UI_TEXT); ui_txt_fit(x + 90, y + 51, cw - 90, facts, 13, 0, UI_SUB); y += 92;
    bool wait = phase == CHECKING || phase == INSTALLING, bad = phase == FAILED, done = phase == INSTALLED || phase == FINISHED; int glyph = bad ? G_WARN : done ? G_CHECK_CIRCLE : phase == READY ? G_INFO : phase == RUNNING ? G_PLAY : G_TIMER;
    ui_card(x, y, cw, wait ? 66 : 48); ui_glyph(glyph, x + 16, y + 15, 18, bad ? UI_RED : done ? UI_GREEN : ui_shade(ui_accent, 20)); ui_txt_fit(x + 46, y + 24, cw - 60, message, 14, 0, bad ? 0xFF8A80 : UI_TEXT);
    if (wait) { int bw = cw - 62, part = bw / 4, at = (int)(app_ms() / 4 % (uint64_t)(bw + part)) - part; ui_box(x + 46, y + 44, bw, 6, 3, UI_CARD2); int l = at < 0 ? 0 : at, r = at + part > bw ? bw : at + part; if (r - l > 5) ui_box(x + 46 + l, y + 44, r - l, 6, 3, ui_accent); app_animate(); }
    y += (wait ? 66 : 48) + 18; int bottom = h - FOOT - 14;
    if (phase == READY) y = ui_para(x + 2, y, cw - 4, "The files go into your own Applications folder. Other accounts do not see them.\n\nOther packages that this one needs are not installed with it, and nobody has checked who made it. Programs from the Debian archive are easier to install with Software.", 13, 20, UI_SUB, 8);
    else if (wait) ui_para(x + 2, y, cw - 4, "You can close this window. The step is finished in the background.", 13, 20, UI_FAINT, 3);
    if (program_count) {
        bool out = phase == RUNNING || phase == FINISHED; ui_txt(x, y + 8, program_count == 1 ? "Program" : "Programs", 13, 0, UI_SUB); y += 24; int room = bottom - y - (out ? 150 : 0), need = (int)program_count * ROW; list_y = y; list_h = need < room ? need : room; if (list_h < ROW) list_h = ROW;
        ui_card(x, y, cw, list_h); ui_scroll_range(&list_scroll, list_h, need); ui_clip(x, y, cw, list_h);
        for (size_t i = 0; i < program_count; i++) {
            int ry = y + (int)i * ROW - (int)list_scroll.pos; if (ry + ROW < y || ry > y + list_h) continue; const char* leaf = strrchr(programs[i], '/'); leaf = leaf ? leaf + 1 : programs[i];
            ui_hot(UI_ID(PROGRAM, (int)i), x, ry, cw, ROW); ui_hand(UI_CURSOR_HAND); if (i == selected) ui_tint(x + 4, ry + 3, cw - 8, ROW - 6, 8, ui_accent, 90); else if (ui_over(UI_ID(PROGRAM, (int)i))) ui_tint(x + 4, ry + 3, cw - 8, ROW - 6, 8, 0xFFFFFF, 12);
            ui_glyph(G_TERMINAL, x + 16, ry + 14, 18, i == selected ? 0xFFFFFF : UI_SUB); ui_txt_fit(x + 46, ry + 16, cw - 66, leaf, 14, 1, UI_TEXT); ui_txt_fit(x + 46, ry + 32, cw - 66, programs[i], 12, 0, UI_SUB); ui_note_button(x, ry, cw, ROW, leaf);
        }
        ui_unclip(); ui_scrollbar(UI_ID(LIST_BAR, 0), x + cw - 12, y, list_h, &list_scroll); y += list_h + 16;
    }
    if (phase == RUNNING || phase == FINISHED || phase == FAILED) draw_output(x, y, cw, bottom - y);
    int by = h - FOOT + 14; ui_hair(0, h - FOOT, w); ui_button(UI_ID(CLOSE, 0), x, by, 92, 34, "Close", 0, 0);
    const char* label = phase == INSTALLING ? "Installing..." : phase == CHECKING || phase == READY || (phase == FAILED && !program_count) ? "Install" : phase == RUNNING ? "Running..." : "Open"; ui_button(UI_ID(PRIMARY, 0), w - x - 120, by, 120, 34, label, 0, UI_PRIMARY | (primary_enabled() ? 0 : UI_OFF));
    static char last[160]; char line[160]; snprintf(line, sizeof(line), "[64] INSTALLER UI phase=%d primary=%d,%d close=%d,%d selected=%zu", phase, w - x - 60, by + 17, x + 46, by + 17, selected); if (strcmp(line, last)) { strcpy(last, line); puts(line); fflush(stdout); }
}
static void choose(int64_t i) { if (!program_count || working) return; if (i < 0) i = 0; if ((uint64_t)i >= program_count) i = (int64_t)program_count - 1; selected = (size_t)i; ui_scroll_show(&list_scroll, (int)i * ROW, ((int)i + 1) * ROW); app_redraw(); }
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    (void)mods; (void)utf8; int page = list_h / ROW;
    switch (sym) {
    case XKB_KEY_Escape: app_quit(); break; case XKB_KEY_Return: case XKB_KEY_KP_Enter: case XKB_KEY_space: activate(); break;
    case XKB_KEY_Up: choose((int64_t)selected - 1); break; case XKB_KEY_Down: choose((int64_t)selected + 1); break; case XKB_KEY_Page_Up: choose((int64_t)selected - page); break; case XKB_KEY_Page_Down: choose((int64_t)selected + page); break;
    case XKB_KEY_Home: choose(0); break; case XKB_KEY_End: choose((int64_t)program_count - 1); break; default: return false;
    }
    return true;
}
static void click(int id, int x, int y) { (void)id; int hit = ui_at(x, y); switch (UI_KIND(hit)) { case PRIMARY: activate(); break; case CLOSE: app_quit(); break; case PROGRAM: choose(UI_INDEX(hit)); if (app_clicks() == 2) activate(); break; } }
static void wheel(int x, int y, int dx, int dy) { (void)x; (void)dx; ui_scroll_by(out_h && y >= out_y ? &out_scroll : &list_scroll, dy); }
static void drag(int x, int y, int phase_) { static int held; if (!phase_) held = UI_KIND(ui_at(x, y)); if (held == LIST_BAR) ui_scroll_drag(&list_scroll, y, list_y, list_h, phase_); else if (held == OUT_BAR) ui_scroll_drag(&out_scroll, y, out_y + 4, out_h - 8, phase_); }
static bool tick(void) { size_t before = output_size; enum phase was = phase; job_events(); return before != output_size || was != phase; }
static void cleanup(void) {
    closing = true; while (working) { job_events(); if (working) usleep(20000); }
    for (size_t i = 0; i < program_count; i++) free(programs[i]);
    free(programs); if (bundle_fd >= 0) close(bundle_fd); if (apps_fd >= 0) close(apps_fd); puts("[64] INSTALLER UI CLOSED"); fflush(stdout);
}
int package_app_open(const char* path) {
    static const struct app_hooks hooks = {.key = key, .wheel = wheel, .drag = drag, .tick = tick, .tick_ms = 40, .cleanup = cleanup};
    char cwd[PATH_MAX]; bool valid = path && getcwd(cwd, sizeof(cwd)) && local_file(path, cwd, package, sizeof(package)); if (!valid) { snprintf(package, sizeof(package), "No package"); fail("Only a package file on this computer can be opened."); } read_name();
    int id = window_create("Package", 0, 0, 76, 32, draw, NULL); if (id < 0) return id;
    app_size(620, 560, 460, 420); app_unified(UI_HEADER); app_hooks(&hooks); window_set_on_click(id, click); if (valid) start_job(HASH_PACKAGE); return id;
}
