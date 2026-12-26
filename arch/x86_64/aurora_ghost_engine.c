/* Nexus Ghost. Only a user-confirmed button launches a fixed desktop action.
 * No provider-supplied program, argument, filename or command reaches exec. */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "aurora_ghost_engine.h"
#include "aurora_host.h"
#include "aurora_launch.h"

#define PROJECT "/home/nexus/Project"
#define MAX_PROMPT 2048
#define MAX_TEXT 3072
#define MAX_FILE 8192
extern void aurora_child_disconnect(void);

static char leaf[49], answer[MAX_TEXT+1], status[128], heard[512];
static char chat[17], request[17], speech[MAX_TEXT+1];
static char operation;
static pid_t child;
static int channel = -1, reply = -1;
struct result { char type, text[MAX_TEXT+1]; };
_Static_assert(sizeof(struct result) <= 4096, "keep replies within PIPE_BUF");
static const struct action { const char *name, *button, *app; } actions[] = {
    {"notes","Open Notes","notes"}, {"files","Open Files","files"}, {"terminal","Open Terminal","shell"},
    {"calculator","Open Calculator","calculator"}, {"settings","Open Settings","settings"},
    {"monitor","Open Monitor","monitor"}, {"calendar","Open Calendar","calendar"},
    {"paint","Open Paint","paint"}, {"study","Start study setup",NULL}, {"health","Open System Health","settings"}
};
static const struct action* pending;
static void state(const char* s) { snprintf(status,sizeof(status),"%s",s); }
static void say(const char* s) { snprintf(answer,sizeof(answer),"%s",s); }
const char* ghost_file(void) { return *leaf ? leaf : NULL; }
const char* ghost_answer(void) { return answer; }
const char* ghost_status(void) { return status; }
const char* ghost_action(void) { return pending ? pending->button : NULL; }
bool ghost_busy(void) { return child > 0; }
bool ghost_guiding(void) { return child > 0 && operation=='G'; }

static uint64_t now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC,&ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static bool identifier(char id[17]) {
    uint64_t value;
    if (getrandom(&value,sizeof(value),0) != sizeof(value)) return false;
    snprintf(id,17,"%016llx",(unsigned long long)value);
    return true;
}
static bool project_folder(void) {
    struct stat st;
    return !lstat("/home/nexus",&st) && S_ISDIR(st.st_mode) && !lstat(PROJECT,&st) && S_ISDIR(st.st_mode);
}
static bool attachment(char* text) {
    if (!*leaf || !project_folder()) return false;
    int dir = open(PROJECT,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if (dir < 0) return false;
    int fd = openat(dir,leaf,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    close(dir);
    if (fd < 0) return false;
    struct stat st;
    bool ok = !fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_size >= 0 && st.st_size <= MAX_FILE;
    size_t pos = 0;
    while (ok && pos < (size_t)st.st_size) {
        ssize_t n = read(fd,text+pos,(size_t)st.st_size-pos);
        if (n <= 0) { ok = false; break; }
        pos += (size_t)n;
    }
    close(fd);
    text[pos] = 0;
    return ok && pos && !memchr(text,0,pos);
}

/* Match complete phrases only. Even voice-triggered launches need a click. */
static bool local_request(const char* prompt) {
    char q[128]; size_t n = 0; bool space = false;
    for (const unsigned char* p = (const unsigned char*)prompt; *p; p++) {
        if (isspace(*p)) { space = n > 0; continue; }
        if (n + 2 >= sizeof(q)) return false;
        if (space) q[n++] = ' ';
        space = false;
        q[n++] = (char)tolower(*p);
    }
    if (n && strchr(".!?",q[n-1])) n--;
    q[n] = 0;
    if (!strcmp(q,"help") || !strcmp(q,"hi") || !strcmp(q,"hello") || !strcmp(q,"namaste")) {
        say("Try 'notes kholo', 'open calculator', 'system status' or 'study mode'. Click a suggested action only if you want to run it.\n\nAsk in English or Hinglish. From Fork, choose Ask Ghost and press Ctrl+I to include the selected file once.\n\nCtrl+K   Ask about one NexusOS screen\nCtrl+G   Guide a task or say 'Guide' before a voice request\nCtrl+M   Dictate a message\nCtrl+R   Read the answer aloud\nEsc   Stop     Ctrl+N   New chat\n\nCheck the Windows launcher for your model. Review API requests on Windows before sending. Guide minimizes Ghost so you can see the task. Review each action or stop on Windows.");
        return true;
    }
    if (!strcmp(q,"system status") || !strcmp(q,"ram kitni hai") || !strcmp(q,"memory") || !strcmp(q,"ram")) {
        unsigned long total=0,free_kb=0,available=0; char line[160];
        FILE* fp=fopen("/proc/meminfo","re");
        if (fp) {
            while (fgets(line,sizeof(line),fp)) {
                if (sscanf(line,"MemTotal: %lu",&total)==1) continue;
                if (sscanf(line,"MemAvailable: %lu",&available)==1) continue;
                (void)sscanf(line,"MemFree: %lu",&free_kb);
            }
            fclose(fp);
        }
        if (total) snprintf(answer,sizeof(answer),"NexusOS memory\n%lu MiB total, %lu MiB %s.\n\nActivity Monitor shows which programs are using memory.",total/1024,(available?available:free_kb)/1024,available?"available":"free");
        else say("Memory statistics are unavailable. Open Activity Monitor to check the desktop.");
        pending = &actions[5]; return true;
    }
    const char* text = q;
    if (!strncmp(text,"please ",7)) text += 7;
    if (!strncmp(text,"bhai ",5)) text += 5;
    if (!strcmp(text,"study mode") || !strcmp(text,"coding mode") || !strcmp(text,"padhai shuru karo")) text = "open study";
    if (!strcmp(text,"system health")) text = "open health";
    for (size_t i=0;i<sizeof(actions)/sizeof(actions[0]);i++) {
        static const char* const patterns[] = {"open %s","launch %s","start %s","%s kholo","%s khol","%s khol do","%s open karo","%s open kar"};
        for (size_t k=0;k<sizeof(patterns)/sizeof(patterns[0]);k++) {
            char command[64]; snprintf(command,sizeof(command),patterns[k],actions[i].name);
            if (strcmp(text,command)) continue;
            pending=&actions[i];
            if (!pending->app) say("I can open Files, Notes and Terminal together for a study session. No commands will run in Terminal.");
            else snprintf(answer,sizeof(answer),"Select \"%s\" below to continue in NexusOS.",pending->button);
            return true;
        }
    }
    return false;
}

bool ghost_apply(void) {
    const struct action* a=pending;
    if (!a || child) return false;
    pending=NULL; *speech=0;
    const char* folder=project_folder()?PROJECT:NULL;
    bool ok;
    if (!a->app) ok=app_start_aurora("files",folder)&&app_start_aurora("notes",NULL)&&app_start_aurora("shell",folder);
    else ok=app_start_aurora(a->app,!strcmp(a->name,"health")?"health":
                              (!strcmp(a->app,"files")||!strcmp(a->app,"shell"))?folder:NULL);
    state(ok?"Launch requested":"Could not start the program");
    return ok;
}
/* An action is a single allowlisted identifier on its own line. Keep the
 * provider's explanation separate from the label of the confirmation button. */
static bool suggest(const char* data) {
    const char* split=strchr(data,'\n');
    if (!split || !split[1+strspn(split+1," \t\r\n")]) return false;
    for (size_t i=0; i<sizeof(actions)/sizeof(actions[0]); i++) {
        size_t len=strlen(actions[i].name);
        if ((size_t)(split-data)!=len || memcmp(data,actions[i].name,len)) continue;
        pending=&actions[i];
        say(split+1);
        state(pending->app ? "Review the suggested app before opening it" :
              "Study setup opens Files, Notes and Terminal");
        return true;
    }
    return false;
}
void ghost_save(void) {
    if (!*answer || child) return;
    char path[128], tag[17];
    const char* home=getenv("HOME");
    if (!home || home[0]!='/' || strlen(home)>90 || !identifier(tag)) { state("Home folder unavailable"); return; }
    snprintf(path,sizeof(path),"%s/Ghost-%s.txt",home,tag);
    int fd=open(path,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if (fd<0) { state("Cannot create a new note"); return; }
    size_t n=strlen(answer);
    bool ok=write(fd,answer,n)==(ssize_t)n && fsync(fd)==0;
    if (close(fd)) ok=false;
    if (!ok) { state("Could not finish writing the note"); return; }
    state(app_start_aurora("notes",path)?"Saved a new note in Home":"Saved in Home. Could not open Notes.");
}

/* Dedicated opt-in COM2 channel. One LF-delimited frame per request. Identifiers
 * prevent a late reply being displayed in a different conversation. */
static char* encode(char* dst,const char* text) {
    static const char hex[]="0123456789abcdef";
    for (const unsigned char* p=(const unsigned char*)text;*p;p++) { *dst++=hex[*p>>4]; *dst++=hex[*p&15]; }
    return dst;
}
static int digit(unsigned char c) { return c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:-1; }
static bool transmit(const char* buf,size_t len,uint64_t until) {
    while (len && now_ms()<until) {
        ssize_t n=write(channel,buf,len);
        if (n>0) { buf+=n; len-=(size_t)n; }
        else if (n<0 && errno!=EAGAIN && errno!=EINTR) return false;
        else usleep(1000);
    }
    return len==0;
}
static void interrupt(char op) {
    if (channel<0) return;
    char buf[64]; int n=snprintf(buf,sizeof(buf),"\nNXG1 %s %s %c  \n",request,chat,op);
    if (n>0 && n<(int)sizeof(buf)) (void)transmit(buf,(size_t)n,now_ms()+60);
}
/* Only the worker waits for the serial link. Cumulative previews may be
 * dropped if the nonblocking pipe is full. Retry the final record briefly. */
static bool deliver(int fd, const struct result* out) {
    uint64_t until=now_ms()+2000;
    do {
        ssize_t n=write(fd,out,sizeof(*out));
        if (n==(ssize_t)sizeof(*out)) return true;
        if (n>=0 || (errno!=EINTR && errno!=EAGAIN)) return false;
        if (out->type=='P') return true;
        usleep(2000);
    } while (now_ms()<until);
    return false;
}
static bool receive(struct result* out, int fd, char op) {
    char line[2*MAX_TEXT+40],prefix[32],buf[256]; size_t used=0;
    size_t header=(size_t)snprintf(prefix,sizeof(prefix),"NXA1 %s ",request);
    uint64_t until=now_ms()+(op=='G'?720000:235000);
    while (now_ms()<until) {
        ssize_t n=read(channel,buf,sizeof(buf));
        if (n<=0) {
            if (n<0 && errno!=EAGAIN && errno!=EINTR) return false;
            usleep(2000); continue;
        }
        for (ssize_t i=0;i<n;i++) {
            if (buf[i]!='\n') { if (used<sizeof(line)) line[used++]=buf[i]; continue; }
            size_t len=used; used=0;
            if (len<header+4 || len>=sizeof(line) || memcmp(line,prefix,header)) continue;
            char type=line[header];
            bool model=op=='Q' || op=='S';
            if (line[header+1]!=' ' || !(type=='E' || (type=='T' && op!='V') ||
                (type=='U' && op=='V') || (model && (type=='D' || type=='P')))) return false;
            size_t bytes=len-header-2;
            if (bytes%2 || bytes>2*MAX_TEXT) return false;
            for (size_t j=0;j<bytes;j+=2) {
                int h=digit(line[header+2+j]),l=digit(line[header+3+j]);
                if (h<0 || l<0 || (!h && !l)) return false;
                out->text[j/2]=(char)(16*h+l);
            }
            out->type=type; out->text[bytes/2]=0;
            if (type!='P') return true;
            if (!deliver(fd,out)) return false;
        }
    }
    return false;
}
static void finish(void) {
    if (reply>=0) { app_watch(-1); close(reply); reply=-1; }
    if (child>0) { while (waitpid(child,NULL,0)<0 && errno==EINTR) {} child=0; }
    if (channel>=0) { close(channel); channel=-1; }
}
static bool begin(char op,const char* prompt,const char* file) {
    if (!*chat || !identifier(request)) { state("No session identifier available"); return false; }
    channel=open("/dev/ghost",O_RDWR|O_NONBLOCK|O_CLOEXEC);
    if (channel<0) {
        bool busy=errno==EBUSY || errno==EAGAIN;
        if (op=='A') { state(busy?"Ghost is busy":"Read aloud requires the Ghost Windows launcher"); return false; }
        say(busy?"Another Ghost request is active. Wait for it to finish.":"Ghost is unavailable. Enable a model in the Windows launcher and start a new desktop. You can still use Help and desktop shortcuts.");
        state("Desktop tools only"); return true;
    }
    int io[2];
    if (pipe2(io,O_CLOEXEC|O_NONBLOCK)<0) { finish(); state("Cannot start the assistant"); return false; }
    reply=io[0];
    pid_t pid=fork();
    if (!pid) {
        close(reply); aurora_child_disconnect();
        char frame[2*(MAX_TEXT+MAX_FILE)+80];
        char* p=frame+snprintf(frame,sizeof(frame),"\nNXG1 %s %s %c ",request,chat,op);
        p=encode(p,prompt); *p++=' '; p=encode(p,file); *p++='\n';
        struct result out={0};
        if (!transmit(frame,(size_t)(p-frame),now_ms()+15000) || !receive(&out,io[1],op)) {
            interrupt('C');
            out.type='E'; strcpy(out.text,"Ghost did not respond. Check the model in the Windows launcher and try again.");
        }
        _exit(deliver(io[1],&out)?0:1);
    }
    close(io[1]);
    if (pid<0) { finish(); state("Cannot start the assistant"); return false; }
    child=pid; operation=op; app_watch(reply);
    state(op=='A'?"Reading aloud. Press Esc to stop":op=='Q'?"Waiting for a reply. Check Windows for API approval":"Confirm on Windows to continue");
    return true;
}

bool ghost_send(const char* prompt,bool attach) {
    if (child || !prompt || !*prompt || strlen(prompt)>MAX_PROMPT) { state("Enter a short question"); return false; }
    char file[MAX_FILE+1]={0};
    if (attach && !attachment(file)) { state("Choose a non-empty project text file up to 8 KiB"); return false; }
    pending=NULL; *answer=0; *heard=0;
    *speech=0;
    if (!attach && local_request(prompt)) { state("Desktop tools"); return true; }
    return begin('Q',prompt,file);
}
static bool visual(char op,const char* prompt) {
    if (child || !prompt || !prompt[strspn(prompt," \t\r\n")] || strlen(prompt)>MAX_PROMPT) { state("Enter a short question or task"); return false; }
    pending=NULL; *answer=0; *heard=0;
    *speech=0;
    return begin(op,prompt,"");
}
bool ghost_screen(const char* prompt) { return visual('S',prompt); }
bool ghost_guide(const char* prompt) { return visual('G',prompt); }
bool ghost_voice(void) {
    if (child) return false;
    pending=NULL; *answer=0; *heard=0;
    *speech=0;
    return begin('V',"","");
}
bool ghost_can_read(void) { return *speech && !child; }
bool ghost_read_aloud(void) {
    return ghost_can_read() && begin('A',speech,"");
}
bool ghost_tick(void) {
    if (!child) return false;
    struct result r={0};
    ssize_t n=read(reply,&r,sizeof(r));
    if (n<0 && (errno==EAGAIN || errno==EINTR)) return false;
    if (n!=(ssize_t)sizeof(r)) {
        kill(child,SIGKILL); interrupt('C'); finish(); state("Request interrupted");
        if (operation!='A') say("Request interrupted.");
        return true;
    }
    if (r.type=='P') { say(r.text); state("Writing a reply. Press Esc to stop"); return true; }
    finish();
    if (operation=='A') { state(r.type=='E'?r.text:"Finished reading aloud"); return true; }
    if (r.type=='U') { /* Only Windows offline speech recognition can return U. */
        if (strlen(r.text)>=sizeof(heard)) { state("Try a shorter phrase"); say("Voice request too long."); return true; }
        strcpy(heard,r.text);
        if (!strncasecmp(heard,"guide ",6) && heard[6]) {
            if (!begin('G',heard+6,"")) say("Could not start Guide.");
            else if (child) return true;
        } else if (local_request(heard)) state("Voice input");
        else if (!begin('Q',heard,"")) say("Could not send the voice question.");
        else if (child) return true;
    } else if (r.type=='D') {
        if (!suggest(r.text)) {
            pending=NULL; state("Suggestion declined"); say("Ghost suggested an unsupported action. Nothing was opened.");
        }
    } else {
        state(r.type=='E'?"Request ended":"Answer ready");
        say(r.text);
    }
    if ((operation=='Q' || operation=='S') && (r.type=='T' || (r.type=='D' && pending)))
        snprintf(speech,sizeof(speech),"%s",answer);
    if (*heard) {
        char tmp[sizeof(answer)]; strcpy(tmp,answer);
        size_t limit=MAX_TEXT-strlen(heard)-14;
        if (strlen(tmp)>limit) while (limit && ((unsigned char)tmp[limit]&0xc0)==0x80) limit--;
        snprintf(answer,sizeof(answer),"You said: %s\n\n%.*s",heard,(int)limit,tmp);
        *heard=0;
    }
    return true;
}
void ghost_stop(void) {
    if (child) {
        kill(child,SIGKILL);
        interrupt('C');
        finish();
        if (operation=='A') { state("Reading stopped"); return; }
        say("Request stopped."); state("Stopped");
    }
    pending=NULL; *heard=0;
}
void ghost_reset(void) {
    ghost_stop();
    pending=NULL; *heard=0;
    if (*chat && *request) {
        channel=open("/dev/ghost",O_RDWR|O_NONBLOCK|O_CLOEXEC);
        if (channel>=0) { interrupt('R'); finish(); }
    }
    *chat=0; (void)identifier(chat); *request=0; *answer=0; *speech=0;
    state(access("/dev/ghost",F_OK)==0?"Model set in Windows. Review API requests there":"Desktop tools only");
}
void ghost_init(const char* path) {
    ghost_reset();
    *leaf=0;
    if (!path || strncmp(path,PROJECT "/",sizeof(PROJECT))) return;
    const char* name=path+sizeof(PROJECT);
    if (!*name || *name=='.' || strlen(name)>=sizeof(leaf) || strstr(name,"..") ||
        name[strspn(name,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-")]) return;
    snprintf(leaf,sizeof(leaf),"%s",name);
}
