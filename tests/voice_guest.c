/* Test real guest inference without recording any input or launching a GUI. */
#define main voice_entry
#include "../arch/x86_64/nexus_voice.c"
#undef main
#undef NDEBUG
#include <assert.h>
#include <sys/wait.h>

int main(void){
    setbuf(stdout,NULL);
    puts("NEXUS VOICE START");
    char text[WORDS_MAX];
    assert(!recognize("/open.wav",true,text));
    printf("VOICE APP [%s]\n",text);
    assert(!strcmp(text,"open calculator"));
    assert(!strcmp(application(text),"calculator"));
    assert(!answer(text,false));
    assert(!recognize("/stereo.wav",true,text));
    assert(!strcmp(text,"open calculator"));
    puts("VOICE STEREO 48 KHZ PASSED");
    assert(!recognize("/math.wav",true,text));
    printf("VOICE MATH [%s]\n",text);
    assert(!strcmp(text,"what is seven times six"));
    assert(!answer(text,false));
    assert(!recognize("/open.wav",false,text));
    printf("VOICE TRANSCRIPT [%s]\n",text);
    assert(!strcmp(text,"open calculator"));
    assert(!read_document("/guide.txt",text));
    assert(!read_document("/guide.txt",NULL));
    assert(read_document("/guide.txt","unrelated")==1);
    assert(read_document("/silent.wav",NULL)==2);
    assert(!application("open files; anything"));
    assert(!application("open /bin/sh"));
    assert(!application("open files extra"));
    assert(answer("one divided by zero",false));
    assert(recognize("/silent.wav",true,text));
    assert(recognize("/broken.wav",true,text));
    char *args[]={"nexus-voice","--ask","What time is it?"};
    assert(!voice_entry(3,args));
    /* Run the independently compiled binary from its staging path too. */
    int pipefd[2];assert(!pipe(pipefd));
    pid_t child=fork();assert(child>=0);
    if(!child){
        close(pipefd[1]);assert(dup2(pipefd[0],0)==0);close(pipefd[0]);
        execl("/usr/bin/nexus-voice","nexus-voice","--assistant","/guide.txt",(char *)NULL);
        _exit(127);
    }
    close(pipefd[0]);
    static const char input[]="archives\nexit\n";
    assert(write(pipefd[1],input,sizeof(input)-1)==sizeof(input)-1); close(pipefd[1]);
    int status;
    assert(waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
    puts("NEXUS VOICE TEST PASSED");
    return 0;
}
