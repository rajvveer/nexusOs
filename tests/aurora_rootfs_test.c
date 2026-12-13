#define _GNU_SOURCE
#include <stdlib.h>
#undef NDEBUG
#include <assert.h>
#include <sys/wait.h>
#include "../arch/x86_64/aurora_isolate.h"

static void check_run(char **argv,int expected){
    pid_t pid=fork();
    assert(pid>=0);
    if(!pid){
        if(!getuid()) assert(!setgid(1000)&&!setuid(1000));
        assert(!setenv("NEXUS_PARENT","not-for-child",1));
        assert(dup2(STDOUT_FILENO,35)==35);
        _exit(isolate_run(argv));
    }
    int status;
    assert(waitpid(pid,&status,0)==pid);
    if(!WIFEXITED(status)||WEXITSTATUS(status)!=expected)
        dprintf(2,"ROOTFS status=%d expected=%d\n",status,expected);
    assert(WIFEXITED(status)&&WEXITSTATUS(status)==expected);
}
int main(void){
    char *test[]={"--root","/fixture","/bin/busybox","sh","-c",
        "echo pid=$$; [ $$ -eq 1 ] && [ -z \"$NEXUS_PARENT\" ] && [ -f /marker ] && "
        "[ ! -e /sbin/init ] && [ ! -e /../../sbin/init ] && "
        "[ \"$(/bin/busybox id -u)\" = 1000 ] && exit 34; exit 70",NULL};
    check_run(test,34);
#ifdef NEXUS_PROJECT_DEMO
    char *project[]={"--root","/fixture","/bin/busybox","sh","/workspace/demo.sh",NULL};
    check_run(project,0);
#endif
    char *missing[]={"--root","/fixture","/bin/missing",NULL};
    check_run(missing,127);
    char *bad[]={"--root","/","/bin/busybox",NULL};
    check_run(bad,2);
    char *unknown[]={"--root","/unknown","/bin/busybox",NULL};
    check_run(unknown,125);
    puts("AURORA ROOTFS PASSED");
    return 0;
}
