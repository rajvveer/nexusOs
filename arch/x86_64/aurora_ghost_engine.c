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
#include "aurora_settings.h"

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
/* Only these IDs are accepted from a model. Settings IDs are also the fixed
 * page arguments understood by aurora_settings_open(). Aliases are local. */
static const struct action { const char *name, *button, *app, *aliases[4]; } actions[] = {
    {"notes", "Open Notes", "notes", {"note", "notepad", "text editor"}},
    {"files", "Open Files", "files", {"file manager", "project", "project folder"}},
    {"terminal", "Open Terminal", "shell", {"shell", "console"}},
    {"calculator", "Open Calculator", "calculator", {"calc"}},
    {"settings", "Open Settings", "settings", {"system settings"}},
    {"monitor", "Open Monitor", "monitor", {"activity monitor", "task manager", "taskmanager", "system monitor"}},
    {"calendar", "Open Calendar", "calendar", {NULL}},
    {"paint", "Open Paint", "paint", {NULL}},
    {"study", "Start study setup", NULL, {"study mode", "coding mode"}},
    {"health", "Open System Health", "settings", {"system health"}},
    {"home", "Open Nexus Home", "home", {"nexus home"}},
    {"fork", "Open Nexus Fork", "fork", {"nexus fork"}},
    {"photos", "Open Photos", "photos", {"gallery", "pictures"}},
    {"diskutil", "Open Disk Utility", "diskutil", {"disk utility", "disk manager"}},
    {"help", "Open Help", "help", {"nexus help", "nexusos help"}},
    {"about", "About NexusOS", "about", {"about nexusos", "system info", "system information"}},
    {"minesweeper", "Open Minesweeper", "minesweeper", {"mines"}},
    {"screenshot", "Screenshot panel", "screenshot", {"screenshot panel", "screen capture"}},
    {"notifications", "Open Notifications", "notifications", {"notification center", "notification centre"}},
    {"clipboard", "Clipboard history", "clipboard", {"clipboard history"}},
    {"wifi", "Open Wi-Fi", "settings", {"wi-fi", "wi fi"}},
    {"network", "Open Network", "settings", {"internet", "ethernet"}},
    {"bluetooth", "Open Bluetooth", "settings", {NULL}},
    {"displays", "Open Displays", "settings", {"display", "screen", "resolution"}},
    {"sound", "Open Sound", "settings", {"audio", "volume", "microphone"}},
    {"appearance", "Open Appearance", "settings", {"theme", "themes", "dark mode"}},
    {"accessibility", "Open Accessibility", "settings", {"a11y"}},
    {"keyboard", "Open Keyboard", "settings", {"keyboard layout"}},
    {"datetime", "Open Date & Time", "settings", {"date and time", "date & time", "time zone", "clock"}},
    {"defaults", "Open Default Apps", "settings", {"default apps", "default applications"}},
    {"startup", "Open Login Items", "settings", {"login items", "startup apps"}},
    {"privacy", "Open Privacy", "settings", {"permissions"}},
    {"storage", "Open Storage", "settings", {"disk space"}},
    {"users", "Open Users", "settings", {"accounts", "user accounts"}},
    {"upgrade", "Open Upgrade page", "settings", {"system upgrade", "system update"}}
};
#define COUNT(a) (sizeof(a)/sizeof((a)[0]))
/* These actions require a local request. They have no provider ID. */
static const struct action create_note = {.button="Create note"}, edit_file = {.button="Edit in Notes"};
static const struct action quiet_on = {.button="Enable DND"}, quiet_off = {.button="Disable DND"};
static const struct action volume_up = {.button="Raise app volume"}, volume_down = {.button="Lower app volume"};
static const struct action mute = {.button="Mute app"};
static char note_body[MAX_PROMPT+1];
static struct playback { int card, sub, volume; long pid; char name[64]; } playing;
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

static const struct action* named(const char* id) {
    for (size_t i=0;i<COUNT(actions);i++)
        if (!strcmp(actions[i].name,id)) return &actions[i];
    return NULL;
}
static bool page(const struct action* a) {
    return a->app && !strcmp(a->app,"settings") && strcmp(a->name,"settings");
}
static bool strip_suffix(char* text,const char* suffix) {
    size_t n=strlen(text), k=strlen(suffix);
    if (n<=k || strcmp(text+n-k,suffix)) return false;
    text[n-k]=0;
    return true;
}
static const struct action* launch_request(char* text) {
    static const char* const verbs[]={"open ","launch ","start ","show me ","show ","go to "};
    static const char* const endings[]={" kholo"," khol"," khol do"," khol de"," kholna"," open karo"," open kar"," open kar do"};
    strip_suffix(text,",");
    strip_suffix(text,"।");
    bool explicit=false;
    for (size_t i=0;i<COUNT(verbs);i++) {
        if (strncmp(text,verbs[i],strlen(verbs[i]))) continue;
        text+=strlen(verbs[i]);
        if (!strncmp(text,"the ",4)) text+=4;
        explicit=true;
        break;
    }
    for (size_t i=0;!explicit && i<COUNT(endings);i++) {
        explicit=strip_suffix(text,endings[i]);
        if (explicit) strip_suffix(text," ko");
    }
    if (explicit && !strcmp(text,"system settings")) return named("settings");
    bool pane=strip_suffix(text," settings");
    if (!explicit && !pane) return NULL;
    for (size_t i=0;i<COUNT(actions);i++) {
        const struct action* a=&actions[i];
        if (pane && !page(a)) continue;
        if (!strcmp(text,a->name)) return a;
        for (size_t j=0;j<COUNT(a->aliases) && a->aliases[j];j++)
            if (!strcmp(text,a->aliases[j])) return a;
    }
    return NULL;
}

/* Keep punctuation, case and UTF-8 in the user's text. Only the instruction
 * is matched case-insensitively. A model reply never passes through here. */
static bool note_request(const char* prompt) {
    static const char* const prefixes[]={"create a note","create note","create a new note","new note",
        "make a note","take a note","write a note","note likho","note banao","ek note banao","note:"};
    for (size_t i=0;i<COUNT(prefixes);i++) {
        size_t len=strlen(prefixes[i]);
        if (strncasecmp(prompt,prefixes[i],len)) continue;
        const char* body=prompt+len;
        if (prefixes[i][len-1]!=':' && *body && *body!=':' && !isspace((unsigned char)*body)) continue;
        body+=strspn(body," \t");
        if (*body==':') body++;
        body+=strspn(body," \t\r\n");
        if (!*body) { say("Tell me what to put in the note. Try 'note likho: Maths at 5 PM'."); return true; }
        snprintf(note_body,sizeof(note_body),"%s",body);
        snprintf(answer,sizeof(answer),"Create a new text file in Documents/Notes with this text?\n\n%s",note_body);
        pending=&create_note;
        return true;
    }
    return false;
}

/* The desktop mixer controls individual playback streams, not the host PC.
 * With multiple streams, let the user choose in Sound instead of guessing. */
static bool one_stream(struct playback* stream) {
    char reply[256]; int used=0;
    if (!settings_request("app-volumes\n",reply,sizeof(reply))) return false;
    return sscanf(reply,"app card=%d sub=%d pid=%ld volume=%d name=%63s%n",
                  &stream->card,&stream->sub,&stream->pid,&stream->volume,stream->name,&used)==5 &&
           used && !strcmp(reply+used,"\n") && stream->pid>0 && stream->volume>=0 && stream->volume<=100;
}
static int target_volume(const struct action* action) {
    int v=action==&mute ? 0 : playing.volume+(action==&volume_up ? 10 : -10);
    return v<0 ? 0 : v>100 ? 100 : v;
}
static bool volume_request(const struct action* action) {
    if (!one_stream(&playing)) {
        pending=named("sound");
        say("Use Windows for overall volume. Open Sound to adjust individual apps in NexusOS when they are playing.");
    } else if (target_volume(action)==playing.volume) {
        snprintf(answer,sizeof(answer),"%s is already at %d%%.",playing.name,playing.volume);
    } else {
        pending=action;
        snprintf(answer,sizeof(answer),"Change %s from %d%% to %d%%? NexusOS remembers this app's volume. Windows controls overall volume.",
                 playing.name,playing.volume,target_volume(action));
    }
    return true;
}

/* Match complete phrases only. Even voice-triggered launches need a click. */
static bool local_request(const char* prompt) {
    static const char* const prefixes[]={"hey ghost ","ghost ","bhai ","zara ","please ","can you ","could you ","would you "};
    prompt+=strspn(prompt," \t\r\n");
    for (int pass=0;pass<4;pass++) {
        size_t i=0;
        while (i<COUNT(prefixes) && strncasecmp(prompt,prefixes[i],strlen(prefixes[i]))) i++;
        if (i==COUNT(prefixes)) break;
        prompt+=strlen(prefixes[i]);
        prompt+=strspn(prompt," \t\r\n");
    }
    if (note_request(prompt)) return true;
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
    strip_suffix(q," please");
    if (!strcmp(q,"help") || !strcmp(q,"hi") || !strcmp(q,"hello") || !strcmp(q,"namaste")) {
        say("Try 'notes kholo', 'open photos', 'display settings kholo', 'system status' or 'study mode'.\n\n"
            "Try 'note likho: Call Ravi at 5', 'dnd on', 'volume down' or 'open disk utility'. Review the button before confirming any action.\n\n"
            "From Fork, choose Ask Ghost and type 'edit this file' to open it in Notes. Ctrl+I includes the selected file with one question.\n\n"
            "Ctrl+K   Ask about one NexusOS screen\nCtrl+G   Guide a task or say 'Guide' before a voice request\nCtrl+M   Dictate a message\nCtrl+R   Read the answer aloud\nEsc   Stop     Ctrl+N   New chat\n\nCheck the Windows launcher for your model. Review API requests on Windows before sending. Guide minimizes Ghost so you can see the task. Review each action or stop on Windows.");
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
        pending=named("monitor"); return true;
    }
    if (!strcmp(q,"edit this file") || !strcmp(q,"edit current file") || !strcmp(q,"open this file in notes") ||
        !strcmp(q,"edit selected file") || !strcmp(q,"ye file edit karo") || !strcmp(q,"file edit karo")) {
        if (!*leaf) say("Select a file in Nexus Fork, choose Ask Ghost and ask me to edit this file.");
        else {
            pending=&edit_file;
            snprintf(answer,sizeof(answer),"Open %s in Notes for editing? Only your saved edits change the file.",leaf);
        }
        return true;
    }
    if (!strcmp(q,"dnd on") || !strcmp(q,"dnd on karo") || !strcmp(q,"turn on do not disturb") ||
        !strcmp(q,"do not disturb on") || !strcmp(q,"mute notifications")) {
        pending=&quiet_on; say("Turn on Do Not Disturb? NexusOS will keep notifications without showing banners."); return true;
    }
    if (!strcmp(q,"dnd off") || !strcmp(q,"dnd off karo") || !strcmp(q,"turn off do not disturb") ||
        !strcmp(q,"do not disturb off") || !strcmp(q,"unmute notifications")) {
        pending=&quiet_off; say("Turn off Do Not Disturb? NexusOS will show notification banners again."); return true;
    }
    if (!strcmp(q,"volume up") || !strcmp(q,"increase volume") || !strcmp(q,"volume badhao") ||
        !strcmp(q,"awaaz badhao") || !strcmp(q,"turn up the volume")) return volume_request(&volume_up);
    if (!strcmp(q,"volume down") || !strcmp(q,"decrease volume") || !strcmp(q,"volume kam karo") ||
        !strcmp(q,"awaaz kam karo") || !strcmp(q,"turn down the volume")) return volume_request(&volume_down);
    if (!strcmp(q,"mute") || !strcmp(q,"mute audio") || !strcmp(q,"mute karo") || !strcmp(q,"mute sound")) return volume_request(&mute);
    if (!strcmp(q,"study mode") || !strcmp(q,"coding mode") || !strcmp(q,"padhai shuru karo")) pending=named("study");
    else if (!strcmp(q,"system health")) pending=named("health");
    else pending=launch_request(q);
    if (!pending) return false;
    if (!pending->app) say("I can open Files, Notes and Terminal together for a study session. No commands will run in Terminal.");
    else if (!strcmp(pending->name,"notifications")) say("Opening Notifications also marks the current notifications as read.");
    else if (!strcmp(pending->name,"screenshot")) say("Open the Screenshot panel? You choose what to capture there.");
    else snprintf(answer,sizeof(answer),"Select \"%s\" below to continue in NexusOS.",pending->button);
    return true;
}

/* A note created on request belongs in the native notebook. Keep Save answer
 * in Home as before. Never use note text to construct a filename or argument. */
static bool save_text(const char* text,bool notebook) {
    char path[160],name[32],tag[17];
    const char* home=getenv("HOME");
    if (!home || home[0]!='/' || strlen(home)>90 || !identifier(tag)) {
        state("Home folder unavailable"); return false;
    }
    int dir=open(home,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if (dir<0) { state("Home folder unavailable"); return false; }
    if (notebook) {
        static const char* const folders[]={"Documents","Notes"};
        for (size_t i=0;i<COUNT(folders);i++) {
            int next=-1;
            if (!mkdirat(dir,folders[i],0700) || errno==EEXIST)
                next=openat(dir,folders[i],O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
            close(dir);
            if (next<0) { state("Documents/Notes unavailable"); return false; }
            dir=next;
        }
    }
    snprintf(name,sizeof(name),"Ghost-%s.txt",tag);
    snprintf(path,sizeof(path),"%s/%s%s",home,notebook?"Documents/Notes/":"",name);
    int fd=openat(dir,name,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    close(dir);
    if (fd<0) { state("Cannot create a new note"); return false; }
    size_t left=strlen(text);
    while (left) {
        ssize_t n=write(fd,text,left);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) break;
        left-=(size_t)n;
        text+=n;
    }
    bool ok=!left && !fsync(fd);
    if (close(fd)) ok=false;
    if (!ok) { state("Could not finish writing the note"); return false; }
    bool opened=app_start_aurora("notes",path);
    if (notebook) state(opened?"Saved a new note in Documents/Notes":"Saved in Documents/Notes. Could not open Notes.");
    else state(opened?"Saved a new note in Home":"Saved in Home. Could not open Notes.");
    return true;
}
void ghost_save(void) {
    if (*answer && !child) save_text(answer,false);
}

static bool set_volume(const struct action* action) {
    struct playback now;
    if (!one_stream(&now) || now.pid!=playing.pid || now.card!=playing.card || now.sub!=playing.sub ||
        now.volume!=playing.volume || strcmp(now.name,playing.name)) {
        state("Playback changed. Ask again to review the current volume."); return false;
    }
    char command[96],reply[256];
    int v=target_volume(action);
    snprintf(command,sizeof(command),"set-app-volume card=%d sub=%d percent=%d\n",now.card,now.sub,v);
    if (!settings_request(command,reply,sizeof(reply))) { state("Could not change the app volume"); return false; }
    snprintf(status,sizeof(status),"%s volume set to %d%%",now.name,v);
    return true;
}
bool ghost_apply(void) {
    const struct action* a=pending;
    if (!a || child) return false;
    pending=NULL; *speech=0;
    if (a==&create_note) {
        bool saved=save_text(note_body,true);
        *note_body=0;
        if (saved) say(status);
        return saved;
    }
    if (a==&quiet_on || a==&quiet_off) {
        char reply[256];
        if (!settings_request(a==&quiet_on?"set-dnd 1\n":"set-dnd 0\n",reply,sizeof(reply))) {
            state("Could not change Do Not Disturb"); return false;
        }
        state(a==&quiet_on?"Do Not Disturb is on":"Do Not Disturb is off");
        say(status); return true;
    }
    if (a==&volume_up || a==&volume_down || a==&mute) {
        bool changed=set_volume(a);
        say(status); return changed;
    }
    const char* folder=project_folder()?PROJECT:NULL;
    bool ok;
    if (a==&edit_file) {
        char path[sizeof(PROJECT)+sizeof(leaf)]; struct stat st;
        snprintf(path,sizeof(path),PROJECT "/%s",leaf);
        if (!folder || !*leaf || lstat(path,&st) || !S_ISREG(st.st_mode)) {
            state("The selected file is missing or has moved"); return false;
        }
        ok=app_start_aurora("notes",path);
    } else if (!a->app) ok=app_start_aurora("files",folder)&&app_start_aurora("notes",NULL)&&app_start_aurora("shell",folder);
    else ok=app_start_aurora(a->app,page(a)?a->name:
                              (!strcmp(a->app,"files")||!strcmp(a->app,"shell"))?folder:NULL);
    state(ok?"Launch requested":"Could not start the program");
    return ok;
}
/* An action is a single allowlisted identifier on its own line. Keep the
 * provider's explanation separate from the label of the confirmation button. */
static bool suggest(const char* data) {
    const char* split=strchr(data,'\n');
    if (!split || !split[1+strspn(split+1," \t\r\n")]) return false;
    for (size_t i=0; i<COUNT(actions); i++) {
        size_t len=strlen(actions[i].name);
        if ((size_t)(split-data)!=len || memcmp(data,actions[i].name,len)) continue;
        pending=&actions[i];
        say(split+1);
        if (!pending->app) state("Study setup opens Files, Notes and Terminal");
        else if (!strcmp(pending->name,"notifications")) state("Opening Notifications also marks current notifications as read");
        else state("Review the suggested app before opening it");
        return true;
    }
    return false;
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
