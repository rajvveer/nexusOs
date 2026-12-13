/* Trusted developer commands. --root adds a chroot, a private PID namespace,
 * and a fresh environment. Neither mode promises isolation of local sockets. */
#ifndef AURORA_ISOLATE_H
#define AURORA_ISOLATE_H
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <sys/wait.h>
#include <stdlib.h>
#include <limits.h>

static int isolate_write(const char *file,const char *value) {
    int fd=open(file,O_WRONLY|O_CLOEXEC);
    if (fd<0) return -1;
    size_t len=strlen(value);
    ssize_t n=write(fd,value,len);
    int saved=n<0?errno:EIO;
    int result=close(fd);
    if (n==(ssize_t)len) return result;
    errno=saved;
    return -1;
}

static int isolate_setup(const char *root) {
    uid_t uid=getuid();
    gid_t gid=getgid();
    char user[64],group[64];
    if (uid!=geteuid() || gid!=getegid() || !uid) { errno=EPERM; return -1; }
    snprintf(user,sizeof(user),"%u %u 1\n",uid,uid);
    snprintf(group,sizeof(group),"%u %u 1\n",gid,gid);
    if (unshare(CLONE_NEWUSER|CLONE_NEWNET|CLONE_NEWIPC|(root?CLONE_NEWPID:0)) ||
        isolate_write("/proc/self/setgroups","deny") ||
        isolate_write("/proc/self/gid_map",group) ||
        isolate_write("/proc/self/uid_map",user) ||
        prctl(PR_SET_NO_NEW_PRIVS,1,0,0,0)) return -1;
    if(root && (syscall(SYS_close_range,3u,~0u,0u) || chroot(root) || chdir("/")))return -1;
    struct __user_cap_header_struct header={_LINUX_CAPABILITY_VERSION_3,0};
    struct __user_cap_data_struct caps[2]={{0}};
    if (syscall(SYS_capset,&header,caps)) return -1;
    if (getuid()!=uid || getgid()!=gid) { errno=EPERM; return -1; }
    return 0;
}

static inline int isolate_enter(void) { return isolate_setup(NULL); }

static int isolate_root(char **args) {
    if(!args[0]||!args[1]||args[0][0]!='/'||args[1][0]!='/'){
        fputs("Usage: isolate --root /folder /program [args...]\n",stderr);return 2;
    }
    char path[PATH_MAX];
    if(!realpath(args[0],path)){perror("Resolve container root");return 125;}
    if(!strcmp(path,"/")){fputs("Select a separate root directory.\n",stderr);return 2;}
    if(isolate_setup(path)){perror("Set up container root");return 125;}
    pid_t child=fork();
    if(child<0){perror("Start container process");return 125;}
    if(!child){
        char *env[]={"PATH=/bin:/usr/bin:/sbin:/usr/sbin","HOME=/","LANG=C","TERM=xterm",NULL};
        if(getpid()!=1)_exit(125);
        execve(args[1],args+1,env);
        int rc=errno==ENOENT?127:126;
        perror(args[1]);_exit(rc);
    }
    int status;
    while(waitpid(child,&status,0)<0){if(errno!=EINTR){perror("Wait for container");return 125;}}
    return WIFEXITED(status)?WEXITSTATUS(status):128+WTERMSIG(status);
}
static inline int isolate_run(char **args) {
    if(args[0]&&!strcmp(args[0],"--root"))return isolate_root(args+1);
    if (!args[0]) {
        fputs("Usage: isolate PROGRAM [ARG ...]\nPrivate net and SysV IPC. Files and local sockets remain shared.\n",stderr);
        return 2;
    }
    if (isolate_enter()) { perror("Create private namespaces"); return 125; }
    execvp(args[0],args);
    int code=errno==ENOENT?127:126;
    perror(args[0]);
    return code;
}
#endif
