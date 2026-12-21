/* Local US-English WAV decoder and bounded desktop actions. Never evaluate
 * recognized speech as shell input or a path. No recording or networking. */
#define _GNU_SOURCE
#include <ctype.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DATA "/usr/share/nexus-voice/"
#define AUDIO_MAX (30*48000*4+65536)
#define WORDS_MAX 4096
#include "nexus_voice_text.h"

static unsigned u16(const uint8_t *p){ return p[0]|(unsigned)p[1]<<8; }
static unsigned u32(const uint8_t *p){ return u16(p)|u16(p+2)<<16; }

/* Recognizer accepts 16 kHz mono. Downmix signed PCM, then average the
 * input frames falling in each output sample interval. */
static int16_t *wave(const char *path,size_t *samples) {
    int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0){ perror(path); return NULL; }
    struct stat st;
    uint8_t *raw=NULL;
    int16_t *audio=NULL;
    if(fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_size<44||st.st_size>AUDIO_MAX) goto out;
    size_t length=st.st_size;
    raw=malloc(length);
    if(!raw) goto out;
    for(size_t off=0;off<length;){
        ssize_t n=read(fd,raw+off,length-off);
        if(n<=0) goto out;
        off+=(size_t)n;
    }
    if(memcmp(raw,"RIFF",4)||u32(raw+4)!=length-8||memcmp(raw+8,"WAVE",4)) goto out;
    unsigned rate=0,channels=0,bytes=0;
    const uint8_t *pcm=NULL;
    for(size_t pos=12;pos<length;){
        if(length-pos<8) goto out;
        const uint8_t *tag=raw+pos,*body=tag+8;
        unsigned n=u32(tag+4);
        pos+=8;
        if(n>length-pos||(n&1 && n==length-pos)) goto out;
        if(!memcmp(tag,"fmt ",4)){
            if(rate||n<16||u16(body)!=1||u16(body+14)!=16) goto out;
            channels=u16(body+2);rate=u32(body+4);
            if(!channels||channels>2||rate<16000||rate>48000||u16(body+12)!=2*channels ||
               u32(body+8)!=rate*channels*2) goto out;
        }else if(!memcmp(tag,"data",4)){
            if(pcm) goto out;
            pcm=body;bytes=n;
        }
        pos+=n+(n&1);
    }
    if(!rate||!pcm||bytes%(2*channels)) goto out;
    size_t frames=bytes/(2*channels);
    if(frames<rate/5||frames>rate*30) goto out;
    *samples=frames*16000/rate;
    audio=malloc(*samples*sizeof(*audio));
    if(!audio) goto out;
    int peak=0;
    for(size_t i=0;i<*samples;i++){
        size_t start=i*rate/16000,end=(i+1)*rate/16000;
        int sum=0;
        for(size_t j=start*channels;j<end*channels;j++) sum+=(int16_t)u16(pcm+2*j);
        audio[i]=(int16_t)(sum/(int)((end-start)*channels));
        if(abs(audio[i])>peak) peak=abs(audio[i]);
    }
    if(peak<100){ free(audio);audio=NULL; }
out:
    free(raw);close(fd);
    if(!audio) fputs("Expected audible 16-bit PCM WAV, mono or stereo, 16 to 48 kHz, 0.2 to 30 seconds.\n",stderr);
    return audio;
}

/* PocketSphinx 5.1.1 C ABI. The guest needs no Python runtime. */
static int recognize(const char *path,bool commands,char text[WORDS_MAX]){
    size_t samples=0;
    int16_t *audio=wave(path,&samples);
    if(!audio) return 2;
    void *lib=dlopen(DATA "libpocketsphinx.so.5",RTLD_NOW|RTLD_LOCAL);
    if(!lib){ fprintf(stderr,"Speech decoder unavailable: %s\n",dlerror());free(audio);return 2; }
    void *(*config_init)(const void *)=dlsym(lib,"ps_config_init");
    const void *(*set)(void *,const char *,const char *)=dlsym(lib,"ps_config_set_str");
    int (*release)(void *)=dlsym(lib,"ps_config_free");
    void *(*init)(void *)=dlsym(lib,"ps_init");
    int (*start)(void *)=dlsym(lib,"ps_start_utt");
    int (*process)(void *,const int16_t *,size_t,int,int)=dlsym(lib,"ps_process_raw");
    int (*end)(void *)=dlsym(lib,"ps_end_utt");
    const char *(*hyp)(void *,int32_t *)=dlsym(lib,"ps_get_hyp");
    int (*destroy)(void *)=dlsym(lib,"ps_free");
    int result=2;
    void *cfg=NULL,*ps=NULL;
    if(!config_init||!set||!release||!init||!start||!process||!end||!hyp||!destroy) goto out;
    cfg=config_init(NULL);
    if(!cfg || !set(cfg,"loglevel","ERROR") || !set(cfg,"hmm",DATA "en-us") ||
       !set(cfg,"dict",DATA "cmudict-en-us.dict") ||
       !set(cfg,commands?"jsgf":"lm",commands?DATA "commands.jsgf":DATA "en-us.lm.bin")) goto out;
    ps=init(cfg);
    if(!ps||start(ps)<0||process(ps,audio,samples,0,1)<0||end(ps)<0) goto out;
    const char *words=hyp(ps,NULL);
    if(!words||!*words||strlen(words)>=WORDS_MAX) {
        fputs("No complete phrase recognized.\n",stderr);result=1;
    }else{ strcpy(text,words);result=0; }
out:
    if(ps) destroy(ps);
    if(cfg) release(cfg);
    if(result==2) fputs("Check the installed PocketSphinx model and decoder.\n",stderr);
    dlclose(lib); free(audio);
    return result;
}

static const struct { const char *spoken,*id; } apps[]={
    {"calculator","calculator"},{"calendar","calendar"},{"files","files"},{"notes","notes"},
    {"photos","photos"},{"paint","paint"},{"settings","settings"},{"terminal","shell"},
    {"activity monitor","monitor"},{"notifications","notifications"}
};
static const char *application(const char *text){
    if(!strncmp(text,"open ",5)) text+=5;
    else if(!strncmp(text,"launch ",7)) text+=7;
    else return NULL;
    for(size_t i=0;i<sizeof(apps)/sizeof(apps[0]);i++)
        if(!strcmp(text,apps[i].spoken)) return apps[i].id;
    return NULL;
}
static void usage(void){
    puts("nexus-voice --assistant [notes.txt]       Ask about a file or run commands\n"
         "nexus-voice --transcribe recording.wav    Print the words heard\n"
         "nexus-voice --command recording.wav       Answer or preview a command\n"
         "nexus-voice --run recording.wav           Confirm an app launch interactively\n"
         "nexus-voice --ask \"what time is it\"       Type a command\n"
         "nexus-voice --summarize notes.txt         Select key sentences\n"
         "nexus-voice --find notes.txt \"question\"   Search passages by words\n"
         "nexus-voice --search notes.txt query.wav  Search with recorded speech\n"
         "Try 'what is the date', 'what is seven times six', or 'open files'.\n"
         "Use zero to twenty with plus, minus, times or divided by.\n"
         "Say open or launch followed by one of these apps.");
    for(size_t i=0;i<sizeof(apps)/sizeof(apps[0]);i++) printf("%s%s",i?", ":"",apps[i].spoken);
    puts("");
}
static int number(const char *word){
    static const char *names[]={"zero","one","two","three","four","five","six","seven","eight","nine","ten",
        "eleven","twelve","thirteen","fourteen","fifteen","sixteen","seventeen","eighteen","nineteen","twenty"};
    for(int i=0;i<=20;i++) if(!strcmp(word,names[i])) return i;
    if(isdigit((unsigned char)*word)){
        char *last;
        long n=strtol(word,&last,10);
        if(!*last && n<=1000000) return (int)n;
    }
    return -1;
}
static int answer(const char *text,bool run){
    const char *id=application(text);
    if(id){
        if(!run){ printf("Preview: /bin/aurora-app %s\n",id);return 0; }
        char confirm[16];
        printf("Launch %s? Type yes to continue. ",id);fflush(stdout);
        if(!isatty(STDIN_FILENO)||!fgets(confirm,sizeof(confirm),stdin)||strcmp(confirm,"yes\n")){
            puts("Cancelled.");return 1;
        }
        execl("/bin/aurora-app","/bin/aurora-app",id,(char *)NULL);
        perror("Launch");return 1;
    }
    if(!strcmp(text,"show commands")){usage();return 0;}
    bool date=!strcmp(text,"what is the date");
    if(date||!strcmp(text,"what time is it")){
        time_t now=time(NULL);struct tm local;char display[80];
        if(!localtime_r(&now,&local)||!strftime(display,sizeof(display),date?"%A, %d %B %Y":"%H:%M %Z",&local)) return 1;
        puts(display);return 0;
    }
    if(!strncmp(text,"what is ",8)) text+=8;
    char left[20],op[20],right[20],tail;
    bool division=sscanf(text,"%19s divided by %19s %c",left,right,&tail)==2;
    if(division) strcpy(op,"divided");
    if(division || sscanf(text,"%19s %19s %19s %c",left,op,right,&tail)==3){
        int a=number(left),b=number(right);
        if(a>=0&&b>=0){
            if(!strcmp(op,"plus")) printf("%d\n",a+b);
            else if(!strcmp(op,"minus")) printf("%d\n",a-b);
            else if(!strcmp(op,"times")) printf("%lld\n",(long long)a*b);
            else if(!strcmp(op,"divided")&&b) printf("%.10g\n",(double)a/b);
            else { fputs("Invalid operation or division by zero.\n",stderr);return 1; }
            return 0;
        }
    }
    fputs("Unknown request. Use --help to see supported commands.\n",stderr);
    return 1;
}
static void normalize(char *line){
    for(char *p=line;*p;p++) *p=(char)tolower((unsigned char)*p);
    size_t n=strlen(line);
    if(n&&line[n-1]=='?') line[n-1]=0;
}
/* The optional document is fixed by the user's command line. Neither
 * its contents nor a recording can select another file to open. */
static int assistant(const char *document){
    puts(document?"Ask for a passage by topic, or type summary to read key sentences.":
                  "Ask for the time, date, arithmetic, or an app. Type show commands for examples.");
    puts("Type voice followed by a WAV filename to ask by recording. Type exit to leave.");
    char line[WORDS_MAX],heard[WORDS_MAX];
    for(;;){
        fputs("Nexus> ",stdout);fflush(stdout);
        if(!fgets(line,sizeof(line),stdin)) return 0;
        if(!strchr(line,'\n')){
            int c;
            while((c=getchar())!='\n'&&c!=EOF){}
            fputs("Request too long.\n",stderr);continue;
        }
        line[strcspn(line,"\r\n")]=0;
        if(!*line) continue;
        if(!strcmp(line,"exit")||!strcmp(line,"quit")) return 0;
        if(document&&!strcmp(line,"summary")){read_document(document,NULL);continue;}
        if(!strncmp(line,"voice ",6)){
            if(recognize(line+6,!document,heard)) continue;
            printf("Heard: %s\n",heard);
            strcpy(line,heard);
        }
        if(document) read_document(document,line);
        else { normalize(line);answer(line,true); }
    }
}
static int voice_main(int argc,char **argv){
    if(argc==1 || (argc==2&&!strcmp(argv[1],"--help"))){ usage();return 0; }
    if((argc==2||argc==3)&&!strcmp(argv[1],"--assistant")) return assistant(argc==3?argv[2]:NULL);
    if(argc==3&&!strcmp(argv[1],"--summarize")) return read_document(argv[2],NULL);
    if(argc==4&&!strcmp(argv[1],"--find")) return read_document(argv[2],argv[3]);
    if(argc==4&&!strcmp(argv[1],"--search")){
        char question[WORDS_MAX];
        int rc=recognize(argv[3],false,question);
        if(rc) return rc;
        printf("Heard: %s\n",question);
        return read_document(argv[2],question);
    }
    if(argc!=3){ usage();return 2; }
    bool run=!strcmp(argv[1],"--run"),transcribe=!strcmp(argv[1],"--transcribe");
    char text[WORDS_MAX];
    if(!strcmp(argv[1],"--ask")){
        if(strlen(argv[2])>=sizeof(text)) return 2;
        strcpy(text,argv[2]);
        normalize(text);
    }else{
        if(!transcribe&&!run&&strcmp(argv[1],"--command")){usage();return 2;}
        int rc=recognize(argv[2],!transcribe,text);
        if(rc) return rc;
        if(transcribe){ puts(text);return 0; }
        printf("Heard: %s\n",text);
    }
    return answer(text,run);
}
int main(int argc,char **argv){ return voice_main(argc,argv); }
