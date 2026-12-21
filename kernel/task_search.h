/* Offline nearest-example search for installed Aurora commands. Match only
 * launcher entries, never privileged system actions or command arguments. */
#ifndef NEXUS_TASK_SEARCH_H
#define NEXUS_TASK_SEARCH_H
struct task_example { const char *app, *example; };
static const struct task_example task_examples[]={
    {"Activity Monitor","cpu usage"},{"Activity Monitor","memory usage"},{"Activity Monitor","ram kitni hai"},
    {"Activity Monitor","slow computer"},{"Activity Monitor","running processes"},{"Activity Monitor","task manager"},
    {"Files","file manager"},{"Files","find downloads"},{"Files","extract zip rar"},{"Files","folder kholo"},
    {"Files","recover deleted files"},{"Notes","edit text"},{"Notes","write a note"},{"Notes","notepad"},
    {"Network","connect wifi"},{"Network","wi fi"},{"Network","internet settings"},{"Network","pair bluetooth"},
    {"Network","bluetooth device"},{"Network","wifi chalu karo"},{"Network","wireless network"},
    {"Terminal","command prompt"},{"Terminal","linux shell"},{"Terminal","bash"},{"Terminal","docker containers"},
    {"Terminal","cloud sync"},{"Photos","view images"},{"Photos","picture viewer"},{"Photos","photo kholo"},
    {"Photos","rotate picture"},{"Photos","gallery"},{"System Settings","change wallpaper"},
    {"System Settings","change theme"},{"System Settings","sound volume"},{"System Settings","display resolution"},
    {"System Settings","keyboard layout"},{"System Settings","accessibility"},{"Software","install apps"},
    {"Software","app store"},{"Software","software updates"},{"Software","uninstall app"},
    {"Chrome","browse internet"},{"Chrome","web browser"},{"Calculator","calculate numbers"},
    {"Visual Studio Code","code editor"},{"Visual Studio Code","vscode"},{"Calendar","today date"},
    {"Desktop Help","keyboard shortcuts"},{"Nexus Home","dashboard"},{"Nexus Home","disk space"},
    {"Windows Programs","windows games"},{"Windows Programs","windows apps"},{"Wine Configuration","wine settings"}
};

static unsigned task_features(const char *s,unsigned short *features){
    unsigned n=0,prev=0;
    for(;*s && n<40;s++){
        unsigned c=(unsigned char)*s;
        if(c>='A' && c<='Z')c+='a'-'A';
        if(!((c>='a' && c<='z')||(c>='0' && c<='9'))){
            prev=0;
            continue;
        }
        features[n++]=(unsigned short)((prev<<8)|c);
        prev=c;
    }
    return n;
}
/* Multiset bigram Dice score, keeping the first example on exact ties.
 * Forty characters is Spotlight's query bound. No input is retained. */
static const char *task_suggestion(const char *query){
    unsigned short q[40],e[40];
    unsigned n=task_features(query,q),best=59;
    const char *name=0;
    if(n<4)return 0;
    for(unsigned i=0;i<sizeof(task_examples)/sizeof(task_examples[0]);i++){
        unsigned m=task_features(task_examples[i].example,e),pairs=0;
        for(unsigned a=0;a<n;a++)for(unsigned b=0;b<m;b++)if(q[a]==e[b]){
            e[b]=0;pairs++;break;
        }
        unsigned rank=200*pairs/(n+m);
        if(rank>best){best=rank;name=task_examples[i].app;}
    }
    return name;
}
#endif
